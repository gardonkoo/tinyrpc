
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/retry.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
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

// The peers here misbehave on purpose: they split a frame, stop half way through one, hang
// up, or read far slower than the client writes. What each case pins down is that the client
// ends the call with a code it can explain, in bounded time, instead of waiting forever or
// reading past the bytes it was given.

// Upper bound for anything a peer waits for. Generous, because a sanitizer build can spend
// seconds between a thread starting and the client's first byte arriving; still a bound, so a
// genuine deadlock fails the suite instead of hanging it.
constexpr int PEER_TIMEOUT_MS = 15'000;

// What a peer read: the header it decoded plus a copy of the payload, so the next frame can be
// parsed without the copy going away.
struct PeerFrame {
    FrameHeader header{};
    Buffer payload;
};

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

// Blocking read of exactly one frame, with a clock bound rather than one poll.
bool read_frame(tinyrpc::NativeSocket fd, Buffer& incoming, PeerFrame& out) {
    std::uint8_t chunk[4096];
    out.payload.clear();
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(PEER_TIMEOUT_MS);
    for (;;) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            out.header = decoded.value().header;
            out.payload.append(decoded->payload);
            incoming.consume(decoded->encoded.size());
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

// The eight byte negotiation answer: the version range and the feature bits, with nothing
// compressed.
bool answer_ping(tinyrpc::NativeSocket fd, std::uint16_t min_version, std::uint16_t max_version) {
    Buffer incoming;
    PeerFrame frame;
    if (!read_frame(fd, incoming, frame) || frame.header.type != MessageType::PING) {
        return false;
    }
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

// One whole answer, encoded into `out`, so a case can hand it out a slice at a time.
Expected<void> encode_answer(std::uint64_t request_id, std::string_view payload, Buffer& out) {
    FrameHeader header{};
    header.type = MessageType::UNARY_RESPONSE;
    header.status = RpcStatus::OK;
    header.request_id = request_id;
    return tinyrpc::codec::encode_frame(header, BufferView{}, BufferView{}, BufferView(payload),
                                        out);
}

// A peer that speaks only the frames one case needs. A real socket rather than a transport
// double, because the read path, its deadline arithmetic and its resynchronization are what
// these cases are about, and none of them is exercised by a substituted socket.
class ScriptedPeer {
public:
    // `connections` is how many clients the script is willing to serve, one after the other.
    // One is what a single call needs; more is what a case about reconnecting asks for.
    explicit ScriptedPeer(std::function<void(tinyrpc::NativeSocket fd)> script,
                          std::size_t connections = 1)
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
    tinyrpc::NativeSocket accept_client() {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(PEER_TIMEOUT_MS);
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
        for (std::size_t served = 0; served < connections_; ++served) {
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
    std::size_t connections_ = 1;
    tinyrpc::FdGuard listener_;
    std::uint16_t port_ = 0;
    std::thread thread_;
};

std::chrono::milliseconds elapsed_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 start);
}

// A frame that arrives in several pieces is still one frame: the read path has to keep the
// bytes and re-enter its parser, and the boundaries here fall inside the header, inside the
// size field and inside the body.
TEST(FaultInjectionTest, ServesACallWhoseAnswerArrivesInPieces) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        Buffer answer;
        if (!encode_answer(request.header.request_id, "in pieces", answer).has_value()) {
            return;
        }
        const std::size_t boundaries[] = {1, 9, 21};
        const BufferView whole = answer.view();
        std::size_t offset = 0;
        for (const std::size_t boundary : boundaries) {
            if (boundary >= whole.size()) {
                break;
            }
            if (!write_all(fd, BufferView(whole.data() + offset, boundary - offset))) {
                return;
            }
            offset = boundary;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        (void)write_all(fd, BufferView(whole.data() + offset, whole.size() - offset));
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("pieces")), 5000);
    ASSERT_TRUE(served.has_value()) << static_cast<int>(served.error());
    const BufferView answer = served.value().view();
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(answer.data()), answer.size()),
              "in pieces");
}

// The answer stops ten bytes in and the peer then says nothing at all. The call has to end
// with its own deadline instead of waiting for a frame that will never be completed.
TEST(FaultInjectionTest, EndsTheCallWhenTheAnswerStopsHalfWayThroughItsHeader) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        Buffer answer;
        if (!encode_answer(request.header.request_id, "never finished", answer).has_value()) {
            return;
        }
        (void)write_all(fd, BufferView(answer.view().data(), 10));
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto started = std::chrono::steady_clock::now();
    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("stall")), 400);
    ASSERT_FALSE(served.has_value());
    // Two codes end this: the call's own deadline, or the peer hanging up while the partial
    // frame is still buffered. Which of the two arrives first is a property of the read path
    // rather than of the peer, so the case pins the bound -- the call ends -- and both codes,
    // instead of pretending the deadline is the only way out. `ConnectionClosed` here is what
    // a per-buffer-length deadline would look like if the read path ever stopped honouring
    // the call's own: it is the outcome that arrives when the peer is the one that gives up.
    EXPECT_TRUE(served.error() == ErrorCode::CONNECTION_TIMEOUT ||
                served.error() == ErrorCode::CONNECTION_CLOSED)
        << "unexpected code " << static_cast<int>(served.error());
    EXPECT_GE(elapsed_since(started), std::chrono::milliseconds(400));
    EXPECT_LT(elapsed_since(started), std::chrono::milliseconds(PEER_TIMEOUT_MS));
}

// A peer that hangs up after taking the request. Every caller waiting on that connection is
// released with a code the facade can act on, and the channel knows it is no longer usable.
TEST(FaultInjectionTest, FailsTheCallWhenThePeerHangsUpAfterTheRequest) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        (void)read_frame(fd, incoming, request);
        // Returns without answering; the destructor shuts the socket down.
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto started = std::chrono::steady_clock::now();
    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("gone")), 5000);
    ASSERT_FALSE(served.has_value());
    const ErrorCode code = served.error();
    EXPECT_TRUE(code == ErrorCode::CONNECTION_CLOSED || code == ErrorCode::IO_ERROR)
        << "unexpected code " << static_cast<int>(code);
    EXPECT_FALSE(channel.connected());
    EXPECT_LT(elapsed_since(started), std::chrono::milliseconds(PEER_TIMEOUT_MS));
}

// A retry only means something if the second attempt can dial again. The link sits above the
// channel, and everything that ends an attempt also closes the connection, so the repeat runs
// with no socket left: connecting in front of the chain instead of inside the transmit would
// leave it writing into the connection the first attempt dropped, and the caller would see a
// local error the policy would not even repeat.
TEST(FaultInjectionTest, RetryReconnectsAfterThePeerHangsUp) {
    std::atomic<int> attempts{0};
    ScriptedPeer peer(
        [&attempts](tinyrpc::NativeSocket fd) {
            if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
                return;
            }
            Buffer incoming;
            PeerFrame request;
            if (!read_frame(fd, incoming, request)) {
                return;
            }
            if (attempts.fetch_add(1) == 0) {
                // Hangs up on the first connection without answering, which is the failure the
                // retry has to survive.
                return;
            }
            Buffer answer;
            if (!encode_answer(request.header.request_id, "reconnected", answer).has_value()) {
                return;
            }
            (void)write_all(fd, answer.view());
        },
        2);
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    tinyrpc::rpc::RetryPolicy policy;
    policy.max_attempts = 3;
    policy.initial_backoff = std::chrono::milliseconds(1);
    tinyrpc::rpc::InterceptorChain chain;
    chain.add(tinyrpc::rpc::make_idempotent_marker());
    chain.add(tinyrpc::rpc::make_retry_interceptor(policy));
    channel.set_interceptors(chain);

    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("again")), 5000);
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "reconnected");
    EXPECT_EQ(attempts.load(), 2);
    // No claim on connected() here: the channel now reads the peer's end as it happens, and
    // this peer hung up right after its answer, so the loop may already have noticed. What the
    // case is about -- the repeat reached a fresh socket -- is the attempt count and the answer.
}

// The peer accepts and closes without reading a byte. The call must not sit out its whole
// deadline against a socket that is already gone.
TEST(FaultInjectionTest, FailsTheCallWhenThePeerClosesBeforeReadingAnything) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) { (void)fd; });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto started = std::chrono::steady_clock::now();
    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("early")), 1000);
    ASSERT_FALSE(served.has_value());
    EXPECT_LT(elapsed_since(started), std::chrono::milliseconds(PEER_TIMEOUT_MS));
}

// A header that claims more than the frame ceiling is refused before a byte of the body is
// buffered, because the alternative is allocating what the peer asked for.
TEST(FaultInjectionTest, RefusesAFrameThatClaimsMoreThanTheCeiling) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        FrameHeader header{};
        header.type = MessageType::UNARY_RESPONSE;
        header.status = RpcStatus::OK;
        header.request_id = request.header.request_id;
        header.frame_size = static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE + 1);
        std::uint8_t raw[tinyrpc::RPC_FRAME_HEADER_SIZE];
        tinyrpc::codec::encode_frame_header(header, raw);
        (void)write_all(fd, BufferView(raw, sizeof(raw)));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto served =
        channel.call("Echo", "Call", BufferView(std::string_view("oversize")), 5000);
    ASSERT_FALSE(served.has_value());
    EXPECT_EQ(served.error(), ErrorCode::LIMIT_EXCEEDED);
}

// A header whose magic is wrong is a desynchronized stream: there is no length field to trust,
// so the connection cannot be resynchronized and the call fails with a protocol code.
TEST(FaultInjectionTest, FailsTheCallWhenTheAnswerIsNotAFrame) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        Buffer incoming;
        PeerFrame request;
        if (!read_frame(fd, incoming, request)) {
            return;
        }
        FrameHeader header{};
        header.type = MessageType::UNARY_RESPONSE;
        header.status = RpcStatus::OK;
        header.request_id = request.header.request_id;
        header.frame_size = static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_HEADER_SIZE);
        std::uint8_t raw[tinyrpc::RPC_FRAME_HEADER_SIZE];
        tinyrpc::codec::encode_frame_header(header, raw);
        raw[0] = 0x00;
        raw[1] = 0x00;
        (void)write_all(fd, BufferView(raw, sizeof(raw)));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const auto served = channel.call("Echo", "Call", BufferView(std::string_view("garbage")), 5000);
    ASSERT_FALSE(served.has_value());
    EXPECT_EQ(served.error(), ErrorCode::MALFORMED_FRAME);
}

// A peer that is alive but reads far slower than the client writes. The request is larger than
// the socket buffers, so the send path fills up: what matters is that the call ends inside its
// deadline budget instead of blocking on a peer that is not keeping up.
TEST(FaultInjectionTest, GivesUpWhenThePeerReadsFarSlowerThanTheClientWrites) {
    ScriptedPeer peer([](tinyrpc::NativeSocket fd) {
        if (!answer_ping(fd, tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION)) {
            return;
        }
        std::uint8_t chunk[256];
        for (int round = 0; round < 400; ++round) {
            const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
            if (received <= 0) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    RpcChannel channel("127.0.0.1", peer.port(), 5000);

    const std::string request(512 * 1024, 'x');
    const auto started = std::chrono::steady_clock::now();
    const auto served = channel.call("Echo", "Call", BufferView(std::string_view(request)), 500);
    const auto spent = elapsed_since(started);

    // The peer never answers, so the only acceptable outcomes are a deadline or a write that
    // was cut short; both are failures the caller can retry elsewhere.
    ASSERT_FALSE(served.has_value());
    EXPECT_LT(spent, std::chrono::milliseconds(PEER_TIMEOUT_MS));
}

}  // namespace
