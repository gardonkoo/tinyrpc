#include "tinyrpc/rpc/rpc_channel.hpp"
#include "test_socket_compat.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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

}  // namespace
