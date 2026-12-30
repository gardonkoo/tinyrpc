#include "tinyrpc/rpc/rpc_channel.hpp"
#include "test_socket_compat.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::ProtocolVersionRange;
using tinyrpc::codec::RpcStatus;
using tinyrpc::rpc::RpcChannel;

// One frame the peer read, with its bytes copied out of the read buffer so the next
// frame can be parsed without invalidating it.
struct PeerFrame {
    FrameHeader header{};
    Buffer payload;
    // The request's metadata block, which is where a call's trace ids and its deadline
    // travel. A frame that carries none leaves this empty.
    tinyrpc::codec::FrameMetadata metadata;
};

std::string text(const Buffer& buffer) {
    const BufferView view = buffer.view();
    return std::string(reinterpret_cast<const char*>(view.data()), view.size());
}

bool write_all(tinyrpc::NativeSocket fd, BufferView data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t sent = tinyrpc::test::send_bytes(
            fd, data.data() + offset, data.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLOUT;
            if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

// How long the scripted peer waits for the frame it expects. The bound is a clock
// reading rather than "poll once", because a sanitizer build can spend seconds between a
// peer thread starting and the client's first call arriving, and a peer that gave up in
// that window looks exactly like a client that never sent anything: the calls then time
// out against a peer that has already stopped answering. Still bounded, so a genuine
// deadlock fails instead of hanging the suite.
constexpr int PEER_FRAME_TIMEOUT_MS = 15'000;

// Blocking read of exactly one frame.
bool read_frame(tinyrpc::NativeSocket fd, Buffer& incoming, PeerFrame& out) {
    std::uint8_t chunk[4096];
    out.payload.clear();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(PEER_FRAME_TIMEOUT_MS);
    for (;;) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            const tinyrpc::codec::Frame& frame = decoded.value();
            out.header = frame.header;
            out.metadata = frame.metadata;
            out.payload.append(frame.payload);
            incoming.consume(frame.encoded.size());
            return true;
        }
        const auto remaining =
            static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count());
        if (remaining <= 0) {
            return false;
        }
        pollfd pending{};
        pending.fd = fd;
        pending.events = POLLIN;
        if (tinyrpc::test::poll(&pending, 1,
                                static_cast<int>(remaining > 1000 ? 1000 : remaining)) <= 0) {
            continue;
        }
        const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
        if (received <= 0) {
            return false;
        }
        incoming.append(chunk, static_cast<std::size_t>(received));
    }
}

bool answer_ping(tinyrpc::NativeSocket fd, std::uint16_t min_version, std::uint16_t max_version) {
    Buffer incoming;
    PeerFrame frame;
    if (!read_frame(fd, incoming, frame) || frame.header.type != MessageType::PING) {
        return false;
    }
    // The answer shape is the eight byte one: a peer that reads it learns both the range
    // and that this stub refuses to compress anything.
    tinyrpc::codec::Negotiation negotiation;
    negotiation.range = ProtocolVersionRange{min_version, max_version};
    std::uint8_t range[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_negotiation(negotiation, range);

    FrameHeader header{};
    header.type = MessageType::PING;
    header.request_id = frame.header.request_id;
    Buffer encoded;
    const Expected<void> framed = tinyrpc::codec::encode_frame(
        header, BufferView{}, BufferView{}, BufferView(range, sizeof(range)), encoded);
    return framed.has_value() && write_all(fd, encoded.view());
}

// An answer that carries the wait a peer suggests, which is what a refusal on capacity sends.
bool answer_with_hint(tinyrpc::NativeSocket fd, std::uint64_t request_id, std::uint32_t hint_ms) {
    FrameHeader header{};
    header.type = MessageType::UNARY_RESPONSE;
    header.status = RpcStatus::RESOURCE_EXHAUSTED;
    header.request_id = request_id;
    tinyrpc::codec::FrameMetadata metadata;
    metadata.retry_hint_ms = hint_ms;
    Buffer encoded;
    const Expected<void> framed = tinyrpc::codec::encode_frame(header, metadata, BufferView{},
                                                               BufferView{}, BufferView{}, encoded);
    return framed.has_value() && write_all(fd, encoded.view());
}

bool answer(tinyrpc::NativeSocket fd, std::uint64_t request_id, std::string_view payload) {
    FrameHeader header{};
    header.type = MessageType::UNARY_RESPONSE;
    header.status = RpcStatus::OK;
    header.request_id = request_id;
    Buffer encoded;
    const Expected<void> framed = tinyrpc::codec::encode_frame(header, BufferView{}, BufferView{},
                                                               BufferView(payload), encoded);
    return framed.has_value() && write_all(fd, encoded.view());
}

// A peer that speaks only the frames a case needs. It is a real socket rather than a
// transport double, because what is under test is the channel's own reader, its locks
// and its deadline arithmetic, none of which a substituted socket would exercise.
class ScriptedPeer {
public:
    explicit ScriptedPeer(std::function<void(tinyrpc::NativeSocket fd)> script, int connections = 1)
        : script_(std::move(script)), connections_(connections) {
        auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
        if (!listener.has_value()) {
            return;
        }
        listener_ = std::move(listener.value());
        const auto port = tinyrpc::bound_port(listener_.get());
        port_ = port.has_value() ? port.value() : 0;
        thread_ = std::thread([this] { serve(); });
    }

    ~ScriptedPeer() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    ScriptedPeer(const ScriptedPeer&) = delete;
    ScriptedPeer& operator=(const ScriptedPeer&) = delete;

    std::uint16_t port() const noexcept { return port_; }

private:
    // The listener is non-blocking, so accept goes through poll and only the transient
    // errors are retried. The budget is the same clock bound read_frame uses: on a
    // sanitizer build the client may take seconds to make its first connection, and a peer
    // that stopped accepting before that would leave every call waiting for an answer that
    // nobody was there to produce.
    tinyrpc::NativeSocket accept_client() {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(PEER_FRAME_TIMEOUT_MS);
        for (;;) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return tinyrpc::INVALID_NATIVE_SOCKET;
            }
            if (tinyrpc::wait_socket_ready(listener_.get(), true, false, 20) <= 0) {
                continue;
            }
            auto accepted = tinyrpc::accept_socket(listener_.get());
            if (accepted.has_value()) {
                return accepted->release();
            }
        }
    }

    void serve() {
        // One script run per accepted connection, up to the count asked for. A case that
        // expects a reconnect asks for two and tells them apart inside the script, which is
        // the only way to prove the second call went out on a new stream rather than on the
        // one the first call tore down.
        for (int served = 0; served < connections_; ++served) {
            const tinyrpc::NativeSocket fd = accept_client();
            if (!tinyrpc::is_valid_native_socket(fd)) {
                return;
            }
            script_(fd);
            tinyrpc::test::shutdown_both(fd);
            tinyrpc::close_native_socket(fd);
        }
    }

    std::function<void(tinyrpc::NativeSocket fd)> script_;
    int connections_ = 1;
    tinyrpc::FdGuard listener_;
    std::uint16_t port_ = 0;
    std::thread thread_;
};

// Releases every caller at the same moment, so both frames reach the peer before
// either answer is written. Without that the case would pass on a channel that still
// sends one call at a time.
class StartGate {
public:
    void arrive_and_wait(std::size_t total) {
        arrived_.fetch_add(1, std::memory_order_acq_rel);
        while (arrived_.load(std::memory_order_acquire) < total) {
            std::this_thread::yield();
        }
    }

private:
    std::atomic<std::size_t> arrived_{0};
};

// Both answers arrive after both requests are on the wire, and in the opposite order,
// which is only survivable if the channel routes by request id instead of by arrival.
TEST(RpcChannelMultiplexTest, AnswersEveryCallWhenThePeerRepliesOutOfOrder) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame first;
        PeerFrame second;
        if (!read_frame(fd, incoming, first) || !read_frame(fd, incoming, second)) {
            return;
        }
        if (!answer(fd, second.header.request_id, text(second.payload))) {
            return;
        }
        if (!answer(fd, first.header.request_id, text(first.payload))) {
            return;
        }
        // Hold the connection open until the channel goes away, so the
        // callers never see a close that was not part of the case.
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    StartGate gate;
    std::string alpha_text;
    std::string beta_text;
    ErrorCode alpha_error = ErrorCode::OK;
    ErrorCode beta_error = ErrorCode::OK;

    std::thread alpha([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("alpha")), 5000);
        if (got.has_value()) {
            alpha_text = text(got.value());
        } else {
            alpha_error = got.error();
        }
    });
    std::thread beta([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("beta")), 5000);
        if (got.has_value()) {
            beta_text = text(got.value());
        } else {
            beta_error = got.error();
        }
    });
    alpha.join();
    beta.join();

    EXPECT_EQ(alpha_error, ErrorCode::OK);
    EXPECT_EQ(beta_error, ErrorCode::OK);
    EXPECT_EQ(alpha_text, "alpha");
    EXPECT_EQ(beta_text, "beta");
    EXPECT_EQ(channel.negotiated_version().value_or(0), tinyrpc::RPC_PROTOCOL_VERSION);
}

// What the answer says about waiting reaches the caller that has to decide about a repeat.
// The hint is the one thing a refusal knows and a caller cannot: when the capacity is back.
TEST(RpcChannelMultiplexTest, ReportsTheWaitTheAnswerSuggested) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        (void)answer_with_hint(fd, request.header.request_id, 250);
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    tinyrpc::rpc::AttemptReport report;
    const auto refused =
        channel.call("Echo", "Call", BufferView(std::string_view("body")), 5000, {}, &report);

    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(report.frame_written);
    EXPECT_EQ(report.server_hint_ms, 250U);
}

// An answer with no opinion leaves the report at zero, which is what a facade reads as "no
// floor under my own backoff". The metadata-free shape is every answer but a refusal.
TEST(RpcChannelMultiplexTest, ReportsNoWaitWhenTheAnswerHasNoOpinion) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        if (!answer(fd, request.header.request_id, "served")) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    tinyrpc::rpc::AttemptReport report;
    const auto served =
        channel.call("Echo", "Call", BufferView(std::string_view("body")), 5000, {}, &report);

    ASSERT_TRUE(served.has_value());
    EXPECT_EQ(report.server_hint_ms, 0U);
}

// A call that timed out leaves the connection in use. The peer is told to stop, its
// answer still shows up, and that answer is dropped rather than being mistaken for an id
// the peer invented.
TEST(RpcChannelMultiplexTest, CancelsAndDropsTheAnswerToACallThatAlreadyGaveUp) {
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    ScriptedPeer peer([cancelled](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame stale;
        PeerFrame cancel;
        PeerFrame next;
        if (!read_frame(fd, incoming, stale) || !read_frame(fd, incoming, cancel) ||
            !read_frame(fd, incoming, next)) {
            return;
        }
        if (cancel.header.type == MessageType::STREAM_CANCEL &&
            cancel.header.request_id == stale.header.request_id && cancel.payload.size() == 0) {
            cancelled->store(true, std::memory_order_release);
        }
        // Late, and about a request the caller already gave up on.
        if (!answer(fd, stale.header.request_id, "late")) {
            return;
        }
        if (!answer(fd, next.header.request_id, text(next.payload))) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    const auto abandoned = channel.call("Echo", "Call", BufferView(std::string_view("slow")), 300);
    EXPECT_FALSE(abandoned.has_value());
    if (!abandoned.has_value()) {
        EXPECT_EQ(abandoned.error(), ErrorCode::CONNECTION_TIMEOUT);
    }

    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("after")), 4000);
    ASSERT_TRUE(served.has_value());
    EXPECT_EQ(text(served.value()), "after");
    EXPECT_TRUE(cancelled->load(std::memory_order_acquire));
}

// An answer for an id the channel never issued is a peer that lost track of the
// conversation, so every call on the connection fails instead of waiting out its own
// deadline against a stream that can no longer be trusted.
TEST(RpcChannelMultiplexTest, FailsEveryCallWhenAnAnswerNamesNoRequestInFlight) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame first;
        PeerFrame second;
        if (!read_frame(fd, incoming, first) || !read_frame(fd, incoming, second)) {
            return;
        }
        if (!answer(fd, 999999, "orphan")) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    StartGate gate;
    ErrorCode first_error = ErrorCode::OK;
    ErrorCode second_error = ErrorCode::OK;
    std::thread first([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("one")), 4000);
        first_error = got.has_value() ? ErrorCode::OK : got.error();
    });
    std::thread second([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("two")), 4000);
        second_error = got.has_value() ? ErrorCode::OK : got.error();
    });
    first.join();
    second.join();

    EXPECT_NE(first_error, ErrorCode::OK);
    EXPECT_NE(second_error, ErrorCode::OK);
    EXPECT_TRUE(first_error == ErrorCode::MALFORMED_FRAME ||
                second_error == ErrorCode::MALFORMED_FRAME);
    EXPECT_FALSE(channel.connected());
}

// A teardown is not the end of the channel: the call that fails closes the connection, the
// call that is still waiting is failed rather than left on a stream nobody reads, and the
// next call dials again. This is the invariant the teardown path in `RpcChannel::close()`
// has to keep while another thread is mid-call -- the connection it releases is one the
// other caller is standing on, which is why the stream is held by a reference rather than
// freed on the spot.
TEST(RpcChannelMultiplexTest, ReconnectsAfterOneCallTearsDownTheConnectionOfAnother) {
    auto script_runs = std::make_shared<std::atomic<int>>(0);
    ScriptedPeer peer(
        [script_runs](tinyrpc::NativeSocket fd) {
            if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
                return;
            }
            const int run = script_runs->fetch_add(1, std::memory_order_acq_rel);
            Buffer incoming;
            PeerFrame first;
            PeerFrame second;
            if (!read_frame(fd, incoming, first)) {
                return;
            }
            if (run == 0) {
                // Two callers on the first connection: answer neither, and name an id that
                // was never issued, which fails every call on the stream and closes it while
                // the other caller is still waiting for its answer.
                (void)read_frame(fd, incoming, second);
                (void)answer(fd, 999999, "orphan");
                PeerFrame ignored;
                Buffer rest;
                (void)read_frame(fd, rest, ignored);
                return;
            }
            (void)answer(fd, first.header.request_id, "after");
            PeerFrame ignored;
            Buffer rest;
            (void)read_frame(fd, rest, ignored);
        },
        2);
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    StartGate gate;
    ErrorCode first_error = ErrorCode::OK;
    ErrorCode second_error = ErrorCode::OK;
    std::thread first([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("one")), 4000);
        first_error = got.has_value() ? ErrorCode::OK : got.error();
    });
    std::thread second([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("two")), 4000);
        second_error = got.has_value() ? ErrorCode::OK : got.error();
    });
    first.join();
    second.join();

    EXPECT_NE(first_error, ErrorCode::OK);
    EXPECT_NE(second_error, ErrorCode::OK);
    EXPECT_FALSE(channel.connected());

    const auto recovered =
        channel.call("Echo", "Call", BufferView(std::string_view("three")), 4000);
    ASSERT_TRUE(recovered.has_value()) << tinyrpc::to_string(recovered.error());
    EXPECT_EQ(text(recovered.value()), "after");
    EXPECT_EQ(script_runs->load(std::memory_order_acquire), 2);
}

// A peer that reads slowly does not stop a second request from going out: the pending
// table routes the answers by id, so one reader per connection is what turns two callers
// into one stream rather than a lock around the call.
TEST(RpcChannelMultiplexTest, SendsTheSecondCallBeforeTheFirstAnswerIsIn) {
    auto overlapped = std::make_shared<std::atomic<bool>>(false);
    ScriptedPeer peer([overlapped](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame frame;
        if (!read_frame(fd, incoming, frame)) {
            return;
        }
        // The second request can already be in the buffer the first one was read into:
        // TCP promises no segment boundary, so bytes left over prove the overlap as well
        // as a readable socket does. Only an empty buffer means nothing has arrived yet,
        // and then the poll is what decides.
        bool second_arrived = incoming.size() > 0;
        if (!second_arrived) {
            // Both callers are released by the same gate, so the second request is in the
            // socket within microseconds of the first in an unloaded run. The wait is still
            // generous, because a sanitizer build can lose seconds to scheduling and the
            // overlap this test is about would then be missed rather than absent. It stays
            // well under the 4000 ms call budget so the answer still has room.
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            second_arrived = tinyrpc::test::poll(&pending, 1, 3000) > 0;
        }
        if (second_arrived) {
            overlapped->store(true, std::memory_order_release);
        }
        if (!answer(fd, frame.header.request_id, text(frame.payload))) {
            return;
        }
        if (!read_frame(fd, incoming, frame)) {
            return;
        }
        if (!answer(fd, frame.header.request_id, text(frame.payload))) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    StartGate gate;
    std::string first_text;
    std::string second_text;
    std::thread first([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("one")), 4000);
        if (got.has_value()) {
            first_text = text(got.value());
        }
    });
    std::thread second([&] {
        gate.arrive_and_wait(2);
        const auto got = channel.call("Echo", "Call", BufferView(std::string_view("two")), 4000);
        if (got.has_value()) {
            second_text = text(got.value());
        }
    });
    first.join();
    second.join();

    EXPECT_TRUE(overlapped->load(std::memory_order_acquire));
    EXPECT_TRUE(first_text == "one" || second_text == "one");
    EXPECT_TRUE(first_text == "two" || second_text == "two");
    EXPECT_EQ(channel.negotiated_version().value_or(0), tinyrpc::RPC_PROTOCOL_VERSION);
}

// The asynchronous form is submit-then-collect: the bytes are out when call_async returns,
// and the answer is read by whichever thread collects a future. These four cover the two
// halves separately and then together.
TEST(RpcChannelAsyncTest, ReturnsTheAnswerThroughTheFuture) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame frame;
        if (!read_frame(fd, incoming, frame)) {
            return;
        }
        if (!answer(fd, frame.header.request_id, text(frame.payload))) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    std::future<Expected<Buffer>> future =
        channel.call_async("Echo", "Call", BufferView(std::string_view("hello")), 4000);
    const Expected<Buffer> got = future.get();

    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(text(got.value()), "hello");
}

TEST(RpcChannelAsyncTest, SubmitsTwoCallsBeforeCollectingEither) {
    auto overlapped = std::make_shared<std::atomic<bool>>(false);
    ScriptedPeer peer([overlapped](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame first;
        if (!read_frame(fd, incoming, first)) {
            return;
        }
        // Both calls were issued before either future was collected, so the second request
        // is already behind the first one: either in the buffer just read, or in the socket.
        bool second_arrived = incoming.size() > 0;
        if (!second_arrived) {
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            second_arrived = tinyrpc::test::poll(&pending, 1, 3000) > 0;
        }
        if (!second_arrived) {
            return;
        }
        overlapped->store(true, std::memory_order_release);
        if (!answer(fd, first.header.request_id, text(first.payload))) {
            return;
        }
        PeerFrame second;
        if (!read_frame(fd, incoming, second)) {
            return;
        }
        if (!answer(fd, second.header.request_id, text(second.payload))) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    std::future<Expected<Buffer>> first =
        channel.call_async("Echo", "Call", BufferView(std::string_view("one")), 4000);
    std::future<Expected<Buffer>> second =
        channel.call_async("Echo", "Call", BufferView(std::string_view("two")), 4000);

    const Expected<Buffer> first_answer = first.get();
    const Expected<Buffer> second_answer = second.get();

    ASSERT_TRUE(first_answer.has_value());
    ASSERT_TRUE(second_answer.has_value());
    EXPECT_EQ(text(first_answer.value()), "one");
    EXPECT_EQ(text(second_answer.value()), "two");
    EXPECT_TRUE(overlapped->load(std::memory_order_acquire));
}

// A future destroyed before its frame left leaves the peer nothing to stop, and nothing behind in
// the table either. The frame of a call waits for the handshake, and a handshake needs two turns
// of the loop plus the peer's answer, so a caller that drops the future straight after
// call_async returns always drops it before its bytes could be written.
TEST(RpcChannelAsyncTest, DropsACallThatNeverReachedTheWireWithoutTellingThePeer) {
    auto requests_seen = std::make_shared<std::atomic<int>>(0);
    ScriptedPeer peer([requests_seen](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        // The only request this peer reads is the second call's: a call nobody waits for
        // never puts its bytes on the wire, so there is no id to cancel either.
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        requests_seen->fetch_add(1, std::memory_order_acq_rel);
        (void)answer(fd, request.header.request_id, text(request.payload));
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    {
        std::future<Expected<Buffer>> dropped =
            channel.call_async("Echo", "Call", BufferView(std::string_view("gone")), 4000);
        EXPECT_TRUE(dropped.valid());
    }
    // Nobody is waiting, so the id leaves the in-flight table with the future rather than
    // holding a slot until the connection ends.
    EXPECT_EQ(channel.inflight_count(), 0U);

    std::future<Expected<Buffer>> kept =
        channel.call_async("Echo", "Call", BufferView(std::string_view("kept")), 4000);
    const Expected<Buffer> answer_of_kept = kept.get();
    ASSERT_TRUE(answer_of_kept.has_value()) << static_cast<int>(answer_of_kept.error());
    EXPECT_EQ(text(answer_of_kept.value()), "kept");
    EXPECT_EQ(requests_seen->load(std::memory_order_acquire), 1);
}

// A call that already reached the peer is a different matter: the peer may be working on it, so
// dropping the future sends the cancel that says nobody is waiting any more.
TEST(RpcChannelAsyncTest, CancelsTheCallThatReachedThePeerWhenTheFutureIsDestroyed) {
    auto request_seen = std::make_shared<std::atomic<bool>>(false);
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    ScriptedPeer peer([request_seen, cancelled](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        request_seen->store(true, std::memory_order_release);
        // The answer is never written: the only frame this peer expects next is the cancel
        // that says nobody is waiting any more.
        PeerFrame next_frame;
        if (!read_frame(fd, incoming, next_frame)) {
            return;
        }
        if (next_frame.header.type == MessageType::STREAM_CANCEL) {
            cancelled->store(true, std::memory_order_release);
        }
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    std::future<Expected<Buffer>> dropped =
        channel.call_async("Echo", "Call", BufferView(std::string_view("gone")), 4000);
    // Gives the frame time to reach the peer, which is the case this test is about: a request
    // the peer may already be working on.
    for (int attempt = 0; attempt < 4000 && !request_seen->load(std::memory_order_acquire);
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(request_seen->load(std::memory_order_acquire));

    dropped = std::future<Expected<Buffer>>{};
    for (int attempt = 0; attempt < 4000 && !cancelled->load(std::memory_order_acquire);
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(cancelled->load(std::memory_order_acquire));
    EXPECT_EQ(channel.inflight_count(), 0U);
}

// A future that outlives its channel is answered, not walked into. The future holds a weak
// reference, so collecting after the channel is gone finds nothing left to wait on: the teardown
// has already failed the slot, and the hook an admission link registered still runs, exactly
// once, because giving the resource back does not stop mattering when the caller walks away.
TEST(RpcChannelAsyncTest, CollectingAnAnswerAfterTheChannelIsGone) {
    auto hooks = std::make_shared<std::atomic<int>>(0);
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        // No answer is written: this case is about who is left to read one.
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });

    std::future<Expected<Buffer>> future;
    {
        RpcChannel channel("127.0.0.1", peer.port(), 4000);
        tinyrpc::rpc::InterceptorChain chain;
        chain.add([hooks](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) {
            context.on_complete([hooks](const Expected<Buffer>&) {
                hooks->fetch_add(1, std::memory_order_acq_rel);
            });
            return next();
        });
        channel.set_interceptors(std::move(chain));
        future = channel.call_async("Echo", "Call", BufferView(std::string_view("orphan")), 4000);
    }

    const Expected<Buffer> got = future.get();
    ASSERT_FALSE(got.has_value()) << "a channel that is gone cannot answer";
    EXPECT_EQ(got.error(), ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(hooks->load(std::memory_order_acquire), 1);
}

// The other order: the channel goes first, then the future is thrown away. There is no table
// left to take the call out of, and the hook an admission link registered still has to run --
// it belongs to the call's slot, which the future owns whether or not a channel is left.
TEST(RpcChannelAsyncTest, AbandoningAFutureAfterItsChannelIsGoneRunsTheHookOnce) {
    auto hooks = std::make_shared<std::atomic<int>>(0);
    auto hook_error = std::make_shared<std::atomic<int>>(0);
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        // No cancel arrives: the connection it would have travelled on is gone as well.
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });

    std::future<Expected<Buffer>> future;
    {
        RpcChannel channel("127.0.0.1", peer.port(), 4000);
        tinyrpc::rpc::InterceptorChain chain;
        chain.add([hooks, hook_error](tinyrpc::rpc::CallContext& context,
                                      const tinyrpc::rpc::Next& next) {
            context.on_complete([hooks, hook_error](const Expected<Buffer>& outcome) {
                if (!outcome) {
                    hook_error->store(static_cast<int>(outcome.error()), std::memory_order_release);
                }
                hooks->fetch_add(1, std::memory_order_acq_rel);
            });
            return next();
        });
        channel.set_interceptors(std::move(chain));
        future = channel.call_async("Echo", "Call", BufferView(std::string_view("orphan")), 4000);
    }

    // Thrown away uncollected, which is where the abandon path used to reach a core that no
    // longer existed: the flag it tested proved the object had been there, not that it was.
    future = std::future<Expected<Buffer>>{};

    EXPECT_EQ(hooks->load(std::memory_order_acquire), 1);
    EXPECT_EQ(hook_error->load(std::memory_order_acquire),
              static_cast<int>(ErrorCode::CONNECTION_CLOSED));
}

TEST(RpcChannelAsyncTest, RunsTheAdmissionHookOnceWhenTheAnswerArrives) {
    auto hooks = std::make_shared<std::atomic<int>>(0);
    auto deferred_seen = std::make_shared<std::atomic<bool>>(false);
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame frame;
        if (!read_frame(fd, incoming, frame)) {
            return;
        }
        if (!answer(fd, frame.header.request_id, text(frame.payload))) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 4000);

    tinyrpc::rpc::InterceptorChain chain;
    chain.add(
        [hooks, deferred_seen](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) {
            deferred_seen->store(context.deferred_completion(), std::memory_order_release);
            context.on_complete([hooks](const Expected<Buffer>& outcome) {
                if (outcome.has_value()) {
                    hooks->fetch_add(1, std::memory_order_acq_rel);
                }
            });
            return next();
        });
    channel.set_interceptors(std::move(chain));

    std::future<Expected<Buffer>> future =
        channel.call_async("Echo", "Call", BufferView(std::string_view("hooked")), 4000);
    const Expected<Buffer> got = future.get();

    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(text(got.value()), "hooked");
    EXPECT_TRUE(deferred_seen->load(std::memory_order_acquire));
    EXPECT_EQ(hooks->load(std::memory_order_acquire), 1);
}

// A call's trace ids travel with the request. That is what lets one channel serve several calls
// at once: ids parked on the connection would be whoever wrote last, not whoever is calling.
TEST(RpcChannelMultiplexTest, StampsTheCarriedTraceOnItsOwnCall) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const tinyrpc::codec::TraceId trace_id = tinyrpc::trace::new_trace_id();
    tinyrpc::codec::FrameMetadata captured;
    std::mutex capture_mutex;
    ScriptedPeer peer([&captured, &capture_mutex](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(capture_mutex);
            captured = request.metadata;
        }
        if (!answer(fd, request.header.request_id, "served")) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    tinyrpc::codec::FrameMetadata carry;
    carry.trace_id = trace_id;
    carry.span_id = 7;
    const auto served =
        channel.call("Echo", "Call", BufferView(std::string_view("body")), 5000, carry);
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));

    std::lock_guard<std::mutex> lock(capture_mutex);
    ASSERT_TRUE(captured.trace_id.has_value()) << "the request carried no trace id";
    EXPECT_EQ(*captured.trace_id, trace_id);
    ASSERT_TRUE(captured.span_id.has_value());
    EXPECT_EQ(*captured.span_id, 7U);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// The connection's own context is the fallback for a channel one caller owns; what a request
// carries is that request's and wins over it.
TEST(RpcChannelMultiplexTest, ACarriedTraceWinsOverTheChannelsOwn) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const tinyrpc::codec::TraceId channel_trace = tinyrpc::trace::new_trace_id();
    const tinyrpc::codec::TraceId call_trace = tinyrpc::trace::new_trace_id();
    tinyrpc::codec::FrameMetadata captured;
    std::mutex capture_mutex;
    ScriptedPeer peer([&captured, &capture_mutex](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(capture_mutex);
            captured = request.metadata;
        }
        if (!answer(fd, request.header.request_id, "served")) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);
    channel.set_trace_context(channel_trace, 3);

    tinyrpc::codec::FrameMetadata carry;
    carry.trace_id = call_trace;
    carry.span_id = 9;
    const auto served =
        channel.call("Echo", "Call", BufferView(std::string_view("body")), 5000, carry);
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));

    std::lock_guard<std::mutex> lock(capture_mutex);
    ASSERT_TRUE(captured.trace_id.has_value());
    EXPECT_EQ(*captured.trace_id, call_trace) << "the connection default overwrote the call";
    ASSERT_TRUE(captured.span_id.has_value());
    EXPECT_EQ(*captured.span_id, 9U);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

// And with nothing carried, the connection's own context is what goes out: the shape a caller
// that owns its channel keeps using.
TEST(RpcChannelMultiplexTest, ACallWithoutACarryKeepsTheChannelsContext) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const tinyrpc::codec::TraceId channel_trace = tinyrpc::trace::new_trace_id();
    tinyrpc::codec::FrameMetadata captured;
    std::mutex capture_mutex;
    ScriptedPeer peer([&captured, &capture_mutex](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(capture_mutex);
            captured = request.metadata;
        }
        if (!answer(fd, request.header.request_id, "served")) {
            return;
        }
        PeerFrame ignored;
        Buffer rest;
        (void)read_frame(fd, rest, ignored);
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);
    channel.set_trace_context(channel_trace, 3);

    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("body")), 5000);
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));

    std::lock_guard<std::mutex> lock(capture_mutex);
    ASSERT_TRUE(captured.trace_id.has_value());
    EXPECT_EQ(*captured.trace_id, channel_trace);
    ASSERT_TRUE(captured.span_id.has_value());
    EXPECT_EQ(*captured.span_id, 3U);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

}  // namespace
