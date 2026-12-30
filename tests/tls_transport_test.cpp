// The TLS transport seam: the adapter between the reactor and a record layer, driven here by
// a session that answers from a script. No TLS library takes part -- `Session` and `Context`
// are interfaces, so the whole adapter can be exercised in a build that links no backend at
// all, which is exactly the configuration the coverage build uses. What is being checked is
// the part above the cryptography: when plaintext may flow, how a half written record is
// retried, and that a broken socket is reported instead of being mistaken for back pressure.
#include "tinyrpc/net/tls/tls_transport.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/internal/abi_adapter.hpp"
#include "tinyrpc/net/tls/internal/provider_abi.h"
#include "tls_scripted_session.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::close_native_socket;
using tinyrpc::create_tcp_listener;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::FdGuard;
using tinyrpc::INVALID_NATIVE_SOCKET;
using tinyrpc::IoStatus;
using tinyrpc::MutableBufferView;
using tinyrpc::NativeSocket;
using tinyrpc::Transport;
using tinyrpc::test::FakeContext;
using tinyrpc::test::FakeSession;
using tinyrpc::test::FlushStep;
using tinyrpc::test::SessionCounters;
using tinyrpc::tls::Context;
using tinyrpc::tls::HandshakeStatus;
using tinyrpc::tls::make_transport_factory;
using tinyrpc::tls::Session;
using tinyrpc::tls::TlsTransport;
using tinyrpc::tls::internal::AbiContext;

TEST(TlsTransportTest, HandshakeMustFinishBeforePlaintextFlows) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->handshake_result = HandshakeStatus::InProgress;
    session->plaintext = "hello";
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    std::uint8_t buffer[16];
    errno = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), -1);
    EXPECT_EQ(errno, EAGAIN) << "the connection must wait rather than read a short frame";

    errno = 0;
    EXPECT_EQ(transport.write(BufferView("abc")), 0);
    EXPECT_EQ(errno, EAGAIN) << "nothing may go out before the handshake finished";

    const BufferView parts[1] = {BufferView("abc")};
    errno = 0;
    EXPECT_EQ(transport.write_scatter(parts, 1), 0);
    EXPECT_EQ(errno, EAGAIN);

    EXPECT_EQ(transport.last_status(), IoStatus::WOULD_BLOCK)
        << "the same answer a completion backend needs: the socket never saw this call";

    EXPECT_FALSE(transport.handshake_done());
    EXPECT_FALSE(transport.handshake_failed());
    EXPECT_EQ(counters.handshake_calls, 3) << "each call drives the handshake one more step";
    EXPECT_TRUE(raw->written.empty());
}

TEST(TlsTransportTest, AFinishedHandshakeHandsOverPlaintext) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->plaintext = "hello";
    TlsTransport transport(std::move(session));

    std::uint8_t buffer[16];
    const std::ptrdiff_t moved = transport.read(MutableBufferView(buffer, sizeof(buffer)));
    EXPECT_EQ(moved, 5);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(buffer), 5), "hello");
    EXPECT_EQ(transport.last_status(), IoStatus::OK);
    EXPECT_TRUE(transport.handshake_done());
    EXPECT_EQ(counters.handshake_calls, 1) << "a finished handshake is not driven again";
}

TEST(TlsTransportTest, AFailedHandshakeIsFatalAndNotRetried) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->handshake_result = HandshakeStatus::Failed;
    TlsTransport transport(std::move(session));

    // A failed handshake is a verdict, not a wait: the engine will not try again, so reporting
    // "try later" would leave the peer waiting for an event that never comes. Transport's
    // vocabulary calls a negative answer what it is -- the stream is broken.
    std::uint8_t buffer[4];
    errno = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), -1);
    EXPECT_EQ(errno, EPIPE);
    EXPECT_EQ(transport.last_status(), IoStatus::FAILED);
    EXPECT_TRUE(transport.handshake_failed());
    EXPECT_FALSE(transport.handshake_done());

    errno = 0;
    EXPECT_EQ(transport.write(BufferView("abc")), -1);
    EXPECT_EQ(errno, EPIPE);
    EXPECT_EQ(transport.last_status(), IoStatus::FAILED);
    EXPECT_EQ(counters.handshake_calls, 1) << "a failed handshake stays failed";
}

TEST(TlsTransportTest, AReadWithNothingAvailableReportsTryLater) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->read_result = -1;
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    std::uint8_t buffer[4];
    errno = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), -1);
    EXPECT_EQ(errno, EAGAIN) << "the clock starts here, it is not inherited from the backend";
    EXPECT_EQ(transport.last_status(), IoStatus::WOULD_BLOCK);

    raw->read_result = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), 0)
        << "zero still means the peer closed the stream";
    EXPECT_EQ(transport.last_status(), IoStatus::PEER_CLOSED);
}

TEST(TlsTransportTest, WriteFlushesWhatTheHandshakeOwedFirst) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->owed = 6;
    session->flush_script = {FlushStep{4, 0, 2}, FlushStep{2, 0, 0}};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    EXPECT_EQ(transport.write(BufferView("abc")), 3);
    EXPECT_EQ(counters.flushes, 2) << "a partial send is retried until the record is out";
    ASSERT_EQ(raw->written.size(), 1U);
    EXPECT_EQ(raw->written[0], "abc");
}

TEST(TlsTransportTest, AnEmptyWriteOnlyRetriesTheBacklog) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->owed = 3;
    session->flush_script = {FlushStep{0, EAGAIN, 3}};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    EXPECT_EQ(transport.write(BufferView()), 0) << "a full socket is not an error";
    EXPECT_EQ(counters.flushes, 2) << "one to land the handshake, one to retry the backlog";
    EXPECT_TRUE(raw->written.empty()) << "write(empty) is the retry, not a message";
}

TEST(TlsTransportTest, FlushingSurvivesInterruptsAndBackPressure) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->owed = 2;
    session->flush_script = {FlushStep{-1, EINTR, 2}, FlushStep{-1, EAGAIN, 2}};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    EXPECT_EQ(transport.write(BufferView("abcd")), 4);
    EXPECT_EQ(counters.flushes, 3) << "two during the flush, one more after the record";
    ASSERT_EQ(raw->written.size(), 1U);
}

TEST(TlsTransportTest, ABrokenSocketDuringFlushIsAnError) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->owed = 2;
    session->flush_script = {FlushStep{-1, EPIPE, 2}};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    errno = 0;
    EXPECT_EQ(transport.write(BufferView("abcd")), -1);
    EXPECT_EQ(errno, EPIPE) << "the send failure is reported, not retold as back pressure";
    EXPECT_EQ(transport.last_status(), IoStatus::FAILED);
    EXPECT_TRUE(raw->written.empty()) << "nothing is handed to a broken socket";

    std::uint8_t buffer[4];
    errno = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), -1);
    EXPECT_EQ(errno, EPIPE) << "the verdict does not depend on which call found it";
    EXPECT_EQ(transport.last_status(), IoStatus::FAILED);
    errno = 0;
    EXPECT_EQ(transport.write(BufferView("abcd")), -1) << "a dead socket is not retried";
    EXPECT_EQ(raw->written.size(), 0U);
}

TEST(TlsTransportTest, AWriteThatTakesNothingReportsBackPressure) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->write_results = {0};
    TlsTransport transport(std::move(session));

    EXPECT_EQ(transport.write(BufferView("abc")), 0);
    EXPECT_EQ(transport.last_status(), IoStatus::WOULD_BLOCK)
        << "zero accepted is an answer the caller can act on, not a failure";
}

TEST(TlsTransportTest, SmallScatterPartsLeaveAsOneRecord) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    const BufferView parts[3] = {BufferView("abc"), BufferView(), BufferView("def")};
    EXPECT_EQ(transport.write_scatter(parts, 3), 6);
    ASSERT_EQ(raw->written.size(), 1U) << "one frame prefix and body, one cipher record";
    EXPECT_EQ(raw->written[0], "abcdef");
}

TEST(TlsTransportTest, LargeScatterPartsKeepTheirOwnRecords) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    const std::string big(TlsTransport::kScatterMergeLimit, 'x');
    const BufferView parts[2] = {BufferView(big), BufferView(big)};
    EXPECT_EQ(transport.write_scatter(parts, 2), static_cast<std::ptrdiff_t>(big.size() * 2U));
    EXPECT_EQ(raw->written.size(), 2U) << "copying two of these is the cost the limit avoids";
}

TEST(TlsTransportTest, ScatterWritingStopsAtAPartialRecord) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->write_results = {2};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    const std::string big(TlsTransport::kScatterMergeLimit, 'x');
    const BufferView parts[2] = {BufferView("abc"), BufferView(big)};
    EXPECT_EQ(transport.write_scatter(parts, 2), 2)
        << "the answer counts the bytes the engine took, so the caller resends the rest";
    EXPECT_EQ(raw->written.size(), 1U);
}

TEST(TlsTransportTest, ScatterWritingReportsTheFirstRefusal) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->write_results = {-1};
    FakeSession* raw = session.get();
    TlsTransport transport(std::move(session));

    const std::string big(TlsTransport::kScatterMergeLimit, 'x');
    const BufferView parts[2] = {BufferView(big), BufferView(big)};
    EXPECT_EQ(transport.write_scatter(parts, 2), -1);
    EXPECT_EQ(raw->written.size(), 1U) << "a refusal on the first part is passed straight up";
}

TEST(TlsTransportTest, DescriptorAndIdentityComeFromTheSession) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters, static_cast<NativeSocket>(11));
    session->owed = 5;
    session->identity = "service.internal";
    TlsTransport transport(std::move(session));

    EXPECT_EQ(transport.fd(), static_cast<NativeSocket>(11));
    EXPECT_EQ(transport.pending_output(), 5U);
    EXPECT_EQ(transport.peer_identity(), "service.internal");
}

TEST(TlsTransportTest, TheDestructorClosesTheSession) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    {
        TlsTransport transport(std::move(session));
        EXPECT_EQ(transport.fd(), static_cast<NativeSocket>(7));
    }
    EXPECT_EQ(counters.shutdowns, 1) << "close_notify is best effort, once";
    EXPECT_EQ(counters.destructions, 1);
}

TEST(TlsTransportTest, TheFactoryBuildsOneTransportPerAcceptedSocket) {
    const auto context = std::make_shared<FakeContext>();
    const auto factory = make_transport_factory(context);
    ASSERT_TRUE(static_cast<bool>(factory));

    // What the transport reports as its descriptor is the socket the factory was handed, so two
    // accepted sockets are two descriptors, not one number the record layer made up: an event
    // loop registers exactly what the transport reports.
    Expected<FdGuard> first_socket = create_tcp_listener("127.0.0.1", 0);
    Expected<FdGuard> second_socket = create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(first_socket.has_value());
    ASSERT_TRUE(second_socket.has_value());
    const NativeSocket first_fd = first_socket->get();
    const NativeSocket second_fd = second_socket->get();

    const std::unique_ptr<Transport> first = factory(std::move(*first_socket));
    const std::unique_ptr<Transport> second = factory(std::move(*second_socket));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first->fd(), first_fd);
    EXPECT_EQ(second->fd(), second_fd);
    EXPECT_NE(first.get(), second.get());
    ASSERT_EQ(context->accepted.size(), 2U);
    // The context keeps the sockets it was handed, because the session never closes one; the
    // test hands them back.
    for (const NativeSocket handed : context->accepted) {
        close_native_socket(handed);
    }
}

struct FakeAbiState {
    std::uintptr_t seen_socket = 0;
    int context_frees = 0;
    int session_frees = 0;
};

void fake_context_free(void* context) {
    ++static_cast<FakeAbiState*>(context)->context_frees;
}

void* fake_session_new(void* context, uintptr_t socket_handle, char*, size_t) {
    static_cast<FakeAbiState*>(context)->seen_socket = socket_handle;
    return context;
}

void fake_session_free(void* session) {
    ++static_cast<FakeAbiState*>(session)->session_frees;
}

TEST(TlsAbiAdapterTest, PreservesNativeSocketHandleAcrossProviderBoundary) {
    FakeAbiState state;
    tinyrpc_tls_provider_v1 provider{};
    provider.abi_version = TINYRPC_TLS_ABI_VERSION;
    provider.name = "fake";
    provider.context_free = &fake_context_free;
    provider.session_new = &fake_session_new;
    provider.session_free = &fake_session_free;

    const NativeSocket descriptor = static_cast<NativeSocket>(7);
    {
        AbiContext context(&provider, &state);
        std::unique_ptr<Session> session = context.create(FdGuard(descriptor));
        ASSERT_NE(session, nullptr);
        EXPECT_EQ(state.seen_socket, static_cast<std::uintptr_t>(descriptor));
        EXPECT_EQ(session->fd(), descriptor);
    }
    EXPECT_EQ(state.context_frees, 1);
    EXPECT_EQ(state.session_frees, 1);
}

}  // namespace