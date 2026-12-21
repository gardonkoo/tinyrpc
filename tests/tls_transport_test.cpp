// The TLS transport seam: the adapter between the reactor and a record layer, driven here by
// a session that answers from a script. No TLS library takes part -- `Session` and `Context`
// are interfaces, so the whole adapter can be exercised in a build that links no backend at
// all, which is exactly the configuration the coverage build uses. What is being checked is
// the part above the cryptography: when plaintext may flow, how a half written record is
// retried, and that a broken socket is reported instead of being mistaken for back pressure.
#include "tinyrpc/net/tls/tls_transport.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/internal/abi_adapter.hpp"
#include "tinyrpc/net/tls/internal/provider_abi.h"

namespace {

using tinyrpc::BufferView;
using tinyrpc::FdGuard;
using tinyrpc::INVALID_NATIVE_SOCKET;
using tinyrpc::IoStatus;
using tinyrpc::MutableBufferView;
using tinyrpc::NativeSocket;
using tinyrpc::Transport;
using tinyrpc::tls::Capabilities;
using tinyrpc::tls::Context;
using tinyrpc::tls::HandshakeStatus;
using tinyrpc::tls::make_transport_factory;
using tinyrpc::tls::Session;
using tinyrpc::tls::TlsTransport;
using tinyrpc::tls::internal::AbiContext;

// Counters live outside the session because the interesting ones are read after the transport
// has destroyed it: a destructor that skipped shutdown() would be invisible otherwise.
struct SessionCounters {
    int handshake_calls = 0;
    int reads = 0;
    int flushes = 0;
    int shutdowns = 0;
    int destructions = 0;
};

// One flush_pending() answer: what it returns, what errno it leaves behind, and how much
// ciphertext is still owed afterwards.
struct FlushStep {
    std::ptrdiff_t result = 0;
    int error = 0;
    std::size_t owed_after = 0;
};

// A record layer that does exactly what the test tells it to. Every answer the adapter can
// see -- handshake progress, plaintext, a partial write, a broken socket -- is a field here.
class FakeSession final : public Session {
public:
    explicit FakeSession(SessionCounters& counters,
                         NativeSocket descriptor = static_cast<NativeSocket>(7))
        : counters_(counters), descriptor_(descriptor) {}

    ~FakeSession() override { ++counters_.destructions; }

    NativeSocket fd() const noexcept override { return descriptor_; }

    HandshakeStatus handshake() override {
        ++counters_.handshake_calls;
        return handshake_result;
    }

    std::ptrdiff_t read(MutableBufferView destination) override {
        ++counters_.reads;
        if (plaintext.empty()) {
            return read_result;
        }
        const std::size_t moved = std::min(plaintext.size(), destination.size());
        std::memcpy(destination.data(), plaintext.data(), moved);
        plaintext.erase(0, moved);
        return static_cast<std::ptrdiff_t>(moved);
    }

    std::ptrdiff_t write(BufferView source) override {
        written.emplace_back(source.as_string_view());
        if (write_results.empty()) {
            return static_cast<std::ptrdiff_t>(source.size());
        }
        const std::ptrdiff_t result = write_results.front();
        write_results.erase(write_results.begin());
        return result;
    }

    std::ptrdiff_t flush_pending() override {
        ++counters_.flushes;
        if (flush_script.empty()) {
            owed = 0;
            return 0;
        }
        const FlushStep step = flush_script.front();
        flush_script.erase(flush_script.begin());
        errno = step.error;
        owed = step.owed_after;
        return step.result;
    }

    std::size_t pending_output() const override { return owed; }

    std::string peer_identity() const override { return identity; }

    void shutdown() noexcept override { ++counters_.shutdowns; }

    HandshakeStatus handshake_result = HandshakeStatus::Done;
    std::string plaintext;
    std::ptrdiff_t read_result = 0;
    std::size_t owed = 0;
    std::string identity = "peer.example";
    std::vector<std::ptrdiff_t> write_results;
    std::vector<FlushStep> flush_script;
    std::vector<std::string> written;

private:
    SessionCounters& counters_;
    NativeSocket descriptor_ = static_cast<NativeSocket>(7);
};

// A configuration that hands out the scripted sessions above and records what it was given.
class FakeContext final : public Context {
public:
    std::unique_ptr<Session> create(FdGuard socket) override {
        accepted.push_back(socket.release());
        return std::make_unique<FakeSession>(counters_, static_cast<NativeSocket>(9));
    }

    const Capabilities& capabilities() const noexcept override { return capabilities_; }

    std::string_view provider() const noexcept override { return "fake"; }

    std::vector<NativeSocket> accepted;

private:
    Capabilities capabilities_{};
    SessionCounters counters_;
};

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

TEST(TlsTransportTest, AFailedHandshakeIsNotRetried) {
    SessionCounters counters;
    auto session = std::make_unique<FakeSession>(counters);
    session->handshake_result = HandshakeStatus::Failed;
    TlsTransport transport(std::move(session));

    std::uint8_t buffer[4];
    errno = 0;
    EXPECT_EQ(transport.read(MutableBufferView(buffer, sizeof(buffer))), -1);
    EXPECT_EQ(errno, EAGAIN);
    EXPECT_TRUE(transport.handshake_failed());
    EXPECT_FALSE(transport.handshake_done());

    errno = 0;
    EXPECT_EQ(transport.write(BufferView("abc")), 0);
    EXPECT_EQ(errno, EAGAIN);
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

    const std::unique_ptr<Transport> first = factory(FdGuard(INVALID_NATIVE_SOCKET));
    const std::unique_ptr<Transport> second = factory(FdGuard(INVALID_NATIVE_SOCKET));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first->fd(), static_cast<NativeSocket>(9));
    EXPECT_NE(first.get(), second.get());
    EXPECT_EQ(context->accepted.size(), 2U);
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