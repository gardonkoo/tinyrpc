// A call that ends for a reason other than its handler: the peer resets the stream, the caller's
// deadline passes, or the handler fails the call itself. Every one of them has to reach a handler
// parked in recv() -- a worker blocked on a message no peer will send is exactly the thing a
// cancellation is for -- and name one reason, the first one, because a stream erased as a
// consequence of a reset must not report the erasure instead of the reset.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/grpc.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::GrpcStream;
using tinyrpc::http2::Http2Server;

namespace raw_h2 = ::tinyrpc::http2::internal;

std::string grpc_payload(std::string_view payload) {
    return tinyrpc::http2::encode_grpc_message(BufferView(payload));
}

int as_int(ErrorCode error) { return static_cast<int>(error); }

// What the handler learned about its own call, for the parts the peer cannot observe: which reason
// woke it out of recv(), and what the handle answered once it knew.
struct Report {
    // Set once the handler is inside the recv() that has to be interrupted, so a case does not
    // reset the stream or close the connection before there is anything to wake.
    std::atomic<int> parked{0};
    std::atomic<int> woke{0};
    std::atomic<int> recv_error{0};
    std::atomic<int> cancelled{0};
    std::atomic<int> send_error{0};
    std::atomic<int> finish_ok{0};
    std::atomic<int> fail_ok{0};
    std::atomic<std::uint64_t> deadline{0};
};

class GrpcCancelTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        Http2Server::Options options;
        pool_ = std::make_shared<tinyrpc::ThreadPool>();
        ASSERT_TRUE(pool_->start().has_value());
        options.handler_pool = pool_;
        server_ = std::make_unique<Http2Server>(reactor_, options);

        const std::shared_ptr<Report> wait = wait_;
        // One message, then a recv() that has nothing left to read: the peer has to do something
        // to end this call, and the handler has to hear about it.
        server_->route_stream("/Cancel/Wait", [wait](GrpcStream stream) {
            wait->deadline.store(stream.deadline_ms(), std::memory_order_release);
            Buffer message;
            const Expected<bool> first = stream.recv(message);
            if (!first.has_value() || !first.value()) {
                wait->recv_error.store(first.has_value() ? 0 : as_int(first.error()),
                                       std::memory_order_release);
                wait->woke.store(1, std::memory_order_release);
                return;
            }
            wait->parked.store(1, std::memory_order_release);
            Buffer again;
            const Expected<bool> woken = stream.recv(again);
            wait->recv_error.store(woken.has_value() ? 0 : as_int(woken.error()),
                                   std::memory_order_release);
            wait->cancelled.store(stream.cancelled() ? 1 : 0, std::memory_order_release);
            const Expected<void> written = stream.send(BufferView(std::string("late")));
            wait->send_error.store(written.has_value() ? 0 : as_int(written.error()),
                                   std::memory_order_release);
            wait->finish_ok.store(stream.finish().has_value() ? 1 : 0, std::memory_order_release);
            wait->woke.store(1, std::memory_order_release);
        });
        // The same wait with nothing to read first: the caller sent headers carrying a deadline and
        // no message, so the deadline is the only thing that can end the call.
        const std::shared_ptr<Report> timeout = timeout_;
        server_->route_stream("/Cancel/Timeout", [timeout](GrpcStream stream) {
            timeout->deadline.store(stream.deadline_ms(), std::memory_order_release);
            timeout->parked.store(1, std::memory_order_release);
            Buffer message;
            const Expected<bool> woken = stream.recv(message);
            timeout->recv_error.store(woken.has_value() ? 0 : as_int(woken.error()),
                                      std::memory_order_release);
            timeout->cancelled.store(stream.cancelled() ? 1 : 0, std::memory_order_release);
            timeout->woke.store(1, std::memory_order_release);
        });
        // A handler with its own verdict: the status on the wire is the one it named, not a
        // generic failure chosen by the endpoint.
        const std::shared_ptr<Report> refuse = refuse_;
        server_->route_stream("/Cancel/Refuse", [refuse](GrpcStream stream) {
            Buffer message;
            (void)stream.recv(message);
            refuse->fail_ok.store(stream.fail(ErrorCode::PERMISSION_DENIED).has_value() ? 1 : 0,
                                  std::memory_order_release);
            refuse->cancelled.store(stream.cancelled() ? 1 : 0, std::memory_order_release);
            refuse->woke.store(1, std::memory_order_release);
        });
        // A handler that throws: the call is answered, because a stream left without a status is a
        // stream its caller waits on.
        server_->route_stream("/Cancel/Boom", [](GrpcStream stream) {
            (void)stream;
            throw std::runtime_error("boom");
        });
        // The connection itself goes away: there is no stream left to reset, and the handler must
        // still learn that the call is over instead of waiting for a peer that is gone.
        const std::shared_ptr<Report> closing = close_;
        server_->route_stream("/Cancel/Close", [closing](GrpcStream stream) {
            Buffer message;
            const Expected<bool> first = stream.recv(message);
            if (!first.has_value() || !first.value()) {
                closing->recv_error.store(first.has_value() ? 0 : as_int(first.error()),
                                          std::memory_order_release);
                closing->woke.store(1, std::memory_order_release);
                return;
            }
            closing->parked.store(1, std::memory_order_release);
            Buffer again;
            const Expected<bool> woken = stream.recv(again);
            closing->recv_error.store(woken.has_value() ? 0 : as_int(woken.error()),
                                      std::memory_order_release);
            closing->cancelled.store(stream.cancelled() ? 1 : 0, std::memory_order_release);
            closing->woke.store(1, std::memory_order_release);
        });

        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
        pool_->stop();
    }

    std::unique_ptr<tinyrpc::test::RawH2Peer> connect_peer() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return nullptr;
        }
        auto peer = std::make_unique<tinyrpc::test::RawH2Peer>(socket->get());
        EXPECT_TRUE(peer->handshake());
        socket_.push_back(std::move(socket.value()));
        return peer;
    }

    std::shared_ptr<Report> wait_ = std::make_shared<Report>();
    std::shared_ptr<Report> timeout_ = std::make_shared<Report>();
    std::shared_ptr<Report> refuse_ = std::make_shared<Report>();
    std::shared_ptr<Report> close_ = std::make_shared<Report>();
    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcCancelTest, PeerResettingTheStreamCancelsTheHandler) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Cancel/Wait"));
    ASSERT_TRUE(peer->data(1, grpc_payload("go"), false));
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return wait_->parked.load() == 1; }));
    // The peer gives up on the call. Nothing it sends afterwards can reach this stream, but the
    // handler is inside recv() and has to be told that, or the worker waits for ever.
    ASSERT_TRUE(peer->reset(1, raw_h2::FrameError::Cancel));
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return wait_->woke.load() == 1; }));
    // Cancelled, not the closed connection the erasure of the same stream brings with it: the
    // first reason is the one reported.
    EXPECT_EQ(wait_->recv_error.load(), as_int(ErrorCode::RPC_CANCELLED));
    EXPECT_EQ(wait_->cancelled.load(), 1);
    // A write and an end after that say the call is over instead of reaching the wire: a frame
    // about a stream this endpoint erased would be a frame about a call that no longer exists.
    EXPECT_EQ(wait_->send_error.load(), as_int(ErrorCode::RPC_CANCELLED));
    EXPECT_EQ(wait_->finish_ok.load(), 1);
    // And the connection is whole: a call after the reset is answered normally, which is what
    // proves nothing was written for the stream that was reset.
    ASSERT_TRUE(peer->open_call("/Cancel/Boom", {}, 3));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(3); }));
    EXPECT_EQ(peer->grpc_status(3), static_cast<int>(GrpcStatus::Internal));
}

TEST_F(GrpcCancelTest, TheCallerDeadlineEndsTheCallItBounded) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    // Headers only, carrying the budget the caller set: no message ever arrives, so nothing but
    // the deadline can end this call.
    ASSERT_TRUE(peer->open_call("/Cancel/Timeout", {{"grpc-timeout", "80m"}}, 1, false));
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return timeout_->parked.load() == 1; }));
    EXPECT_NE(timeout_->deadline.load(), 0U);
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }, 5000));
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::DeadlineExceeded));
    // The handler was let go as well, with the reason the caller was given.
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return timeout_->woke.load() == 1; }));
    EXPECT_EQ(timeout_->recv_error.load(), as_int(ErrorCode::DEADLINE_EXCEEDED));
    EXPECT_EQ(timeout_->cancelled.load(), 1);
}

TEST_F(GrpcCancelTest, AHandlerThatFailsTheCallStatesItsOwnStatus) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Cancel/Refuse"));
    ASSERT_TRUE(peer->data(1, grpc_payload("go"), true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    // The status the handler named, with its reason, rather than a generic failure: a handler
    // knows why its call failed and the peer is owed that.
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::PermissionDenied));
    EXPECT_EQ(peer->grpc_message(1), "PERMISSION_DENIED");
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return refuse_->woke.load() == 1; }));
    EXPECT_EQ(refuse_->fail_ok.load(), 1);
    EXPECT_EQ(refuse_->cancelled.load(), 1);
}

TEST_F(GrpcCancelTest, AHandlerThatThrowsIsAnsweredInternal) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Cancel/Boom"));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    // An exception is still an answer: the caller learns the call failed, with the one status the
    // endpoint can honestly claim for a handler it could not hear from.
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::Internal));
    EXPECT_EQ(peer->grpc_message(1), "INTERNAL_ERROR");
}

TEST_F(GrpcCancelTest, ClosingTheConnectionEndsTheCall) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/Cancel/Close"));
    ASSERT_TRUE(peer->data(1, grpc_payload("go"), false));
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return close_->parked.load() == 1; }));
    // The whole connection goes, without a frame to say why.
    peer.reset();
    socket_.back().reset();
    ASSERT_TRUE(tinyrpc::test::eventually([&] { return close_->woke.load() == 1; }));
    EXPECT_EQ(close_->recv_error.load(), as_int(ErrorCode::CONNECTION_CLOSED));
    EXPECT_EQ(close_->cancelled.load(), 1);
}

}  // namespace
