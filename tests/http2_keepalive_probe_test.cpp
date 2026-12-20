// The HTTP/2 keepalive probe: a connection quiet for keepalive_probe_ms is asked, with a PING,
// whether it is still there, and closed if the acknowledgement does not come back within
// keepalive_probe_timeout_ms. The point of the probe is the case the idle sweep cannot answer --
// a peer that died holds its socket open, and a peer that is alive has nothing to say -- so the
// peers here are hand rolled: the shipped client answers a PING only while it is reading for a
// call, and every case needs a peer that answers nothing or answers and then keeps quiet.
#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::NativeSocket;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::Http2Server;

namespace h2 = ::tinyrpc::http2::internal;

// Waits for a condition the reactor thread publishes. Every assertion here is about something
// that thread does on its own clock, so a fixed sleep would be either flaky or slow.
template <typename Predicate>
bool eventually(Predicate predicate, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

// A peer that speaks just enough HTTP/2 to be asked whether it is alive: the preface, an empty
// SETTINGS, then either an acknowledgement for every PING that arrives or silence.
class RawPeer {
public:
    explicit RawPeer(NativeSocket fd) : fd_(fd) {}

    // The handshake a client owes a new connection before it may read a frame of its own.
    bool handshake() {
        const std::string_view preface = h2::CLIENT_PREFACE;
        return send(preface) && send(h2::make_settings_frame({}, 0));
    }

    // Consumes whatever the endpoint sends for `timeout_ms`, acknowledging each PING when
    // `answer` is set. Returns how many probes were answered; `closed` reports EOF.
    std::size_t pump(int timeout_ms, bool answer, bool* closed = nullptr) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        std::size_t answered = 0;
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  deadline - std::chrono::steady_clock::now())
                                  .count();
            if (left <= 0) {
                break;
            }
            pollfd pending{};
            pending.fd = fd_;
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, static_cast<int>(left)) <= 0) {
                break;
            }
            char chunk[1024];
            const ssize_t received = tinyrpc::test::recv_bytes(fd_, chunk, sizeof(chunk), 0);
            if (received == 0) {
                if (closed != nullptr) {
                    *closed = true;
                }
                break;
            }
            if (received < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                if (closed != nullptr) {
                    *closed = true;
                }
                break;
            }
            incoming_.append(chunk, static_cast<std::size_t>(received));
            answered += consume(answer);
        }
        return answered;
    }

private:
    bool send(std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t sent = tinyrpc::test::send_bytes(
                fd_, bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(sent);
        }
        return true;
    }

    std::size_t consume(bool answer) {
        std::size_t answered = 0;
        std::size_t offset = 0;
        while (incoming_.size() - offset >= h2::FRAME_HEADER_SIZE) {
            const auto header = h2::parse_frame_header(
                BufferView(incoming_.data() + offset, incoming_.size() - offset));
            if (!header.has_value()) {
                break;
            }
            const std::size_t total = h2::FRAME_HEADER_SIZE + header.value().length;
            if (incoming_.size() - offset < total) {
                break;
            }
            if (header.value().type == h2::FrameType::Ping && header.value().length == 8 &&
                !h2::has_flag(header.value(), h2::FLAG_ACK)) {
                std::array<std::uint8_t, 8> payload{};
                std::memcpy(payload.data(), incoming_.data() + offset + h2::FRAME_HEADER_SIZE,
                            payload.size());
                if (answer) {
                    (void)send(h2::make_ping(true, payload));
                }
                ++answered;
            }
            offset += total;
        }
        incoming_.erase(0, offset);
        return answered;
    }

    NativeSocket fd_;
    std::string incoming_;
};

class Http2KeepaliveProbeTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.reset();
    }

    void start_server(std::uint32_t probe_ms, std::uint32_t probe_timeout_ms,
                      std::uint32_t idle_ms) {
        Http2Server::Options options;
        options.keepalive_probe_ms = probe_ms;
        options.keepalive_probe_timeout_ms = probe_timeout_ms;
        options.idle_timeout_ms = idle_ms;
        server_ = std::make_unique<Http2Server>(reactor_, options);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // Connects and completes the handshake, so the cases below differ only in how the peer
    // behaves once the connection is live. The guard is handed back rather than the bare handle:
    // it owns the descriptor, and every case needs it open for the whole of the test.
    tinyrpc::FdGuard connect_raw() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return tinyrpc::FdGuard();
        }
        RawPeer peer(socket->get());
        EXPECT_TRUE(peer.handshake());
        EXPECT_TRUE(eventually([this] { return server_->connection_count() == 1; }));
        return std::move(*socket);
    }

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(Http2KeepaliveProbeTest, ProbesAQuietConnectionThatAnswers) {
    start_server(100, 100, 5000);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawPeer peer(socket.get());
    // Long enough for several intervals: the point is that the probes keep coming, not that one
    // of them happened.
    (void)peer.pump(600, true);

    EXPECT_GE(server_->probes_sent(), 3U);
    EXPECT_EQ(server_->probe_timeouts(), 0U);
    EXPECT_EQ(server_->connection_count(), 1U);
}

TEST_F(Http2KeepaliveProbeTest, ClosesAPeerThatStopsAnswering) {
    start_server(100, 100, 5000);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawPeer peer(socket.get());
    // The probe goes out and nothing comes back, which is what a half open socket looks like from
    // the endpoint's side of the wire.
    (void)peer.pump(150, false);

    EXPECT_TRUE(eventually([this] { return server_->probe_timeouts() == 1; }));
    EXPECT_TRUE(eventually([this] { return server_->connection_count() == 0; }));

    bool closed = false;
    (void)peer.pump(1500, false, &closed);
    EXPECT_TRUE(closed);
}

TEST_F(Http2KeepaliveProbeTest, KeepsAQuietConnectionOffTheIdleSweep) {
    // The idle timeout is shorter than the stretch this case covers on purpose: a peer that
    // answers every probe is saying it is there, so the sweep starts over from the answer and
    // never fires. "Keepalive" has to mean the connection stays, not that it is closed later.
    start_server(100, 100, 300);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawPeer peer(socket.get());
    (void)peer.pump(900, true);

    EXPECT_EQ(server_->connection_count(), 1U);
    EXPECT_EQ(server_->probe_timeouts(), 0U);
    EXPECT_GE(server_->probes_sent(), 3U);
}

TEST_F(Http2KeepaliveProbeTest, LeavesTheIdleSweepToItselfWhenProbingIsOff) {
    // The default: no probe at all, and the idle sweep keeps exactly the reach it always had.
    start_server(0, 100, 200);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawPeer peer(socket.get());
    (void)peer.pump(200, true);

    EXPECT_TRUE(eventually([this] { return server_->connection_count() == 0; }));
    EXPECT_EQ(server_->probes_sent(), 0U);
    EXPECT_EQ(server_->probe_timeouts(), 0U);

    bool closed = false;
    (void)peer.pump(1500, true, &closed);
    EXPECT_TRUE(closed);
}

}  // namespace
