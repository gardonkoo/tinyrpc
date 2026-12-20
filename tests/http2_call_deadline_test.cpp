// The call deadline: a call carries a budget -- the peer's `grpc-timeout`, or the endpoint's
// configured default -- and an endpoint that can answer DEADLINE_EXCEEDED on its own clock, on
// the stream, without waiting for a handler that is taking too long.
//
// Two things are being checked here and they are different: the answer the peer gets (a status on
// the wire, in time), and the fact that the handler is told rather than interrupted. The second is
// cooperative by necessity -- no portable mechanism takes a thread off its work -- so what these
// cases assert is that the context it holds says the call is over, and that whatever it returns
// afterwards is dropped instead of written.
#include <atomic>
#include <chrono>  // IWYU pragma: keep
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "server_harness.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::Http2Server;
using tinyrpc::test::eventually;
using tinyrpc::test::RawH2Peer;
using tinyrpc::test::ServerHarness;

// The gRPC status this endpoint answers a call whose budget ran out. Spelled as the number a peer
// reads off the wire: DeadlineExceeded is 4, and the case is about the code, not about the enum.
constexpr int DEADLINE_EXCEEDED = 4;
constexpr int INVALID_ARGUMENT = 3;
constexpr int OK = 0;

class Http2CallDeadlineTest : public ::testing::Test {
protected:
    void start_server(std::uint32_t default_deadline_ms, std::size_t workers,
                      std::function<void(Http2Server&)> configure = {}) {
        ServerHarness::Config config;
        config.server.default_call_deadline_ms = default_deadline_ms;
        config.workers = workers;
        config.configure = std::move(configure);
        ASSERT_TRUE(harness_.start(std::move(config)).has_value());
    }

    Http2Server& server() { return harness_.server(); }

    // A peer on a live connection, so the cases differ only in what they send and what the handler
    // does. The guard owns the descriptor and outlives the peer.
    tinyrpc::FdGuard connect_raw() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", harness_.port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return tinyrpc::FdGuard();
        }
        RawH2Peer peer(socket->get());
        EXPECT_TRUE(peer.handshake());
        EXPECT_TRUE(eventually([this] { return server().connection_count() == 1; }));
        return std::move(*socket);
    }

    ServerHarness harness_;
};

TEST_F(Http2CallDeadlineTest, AnswersAHandlerThatOutlivedThePeersDeadline) {
    // One worker and a handler that sleeps past the budget: the deadline has to be answered from
    // the reactor while that worker is still busy, which is the whole point of the feature.
    start_server(0, 1, [](Http2Server& server) {
        server.route("/deadline/Slow", [](const GrpcRequest& request) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/Slow", "late", {{"grpc-timeout", "100m"}}));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), DEADLINE_EXCEEDED);
    EXPECT_EQ(server().deadline_exceeded_count(), 1U);
    // The connection outlives the call: a peer that gave up on one stream can use the rest.
    EXPECT_EQ(server().connection_count(), 1U);
    // The handler finishes anyway -- it was told, not stopped -- and its answer is dropped when it
    // arrives, because the stream it belonged to is gone.
    EXPECT_TRUE(eventually([this] { return server().dropped_reply_count() == 1U; }, 3000));
}

TEST_F(Http2CallDeadlineTest, RefusesTheAnswerAnInlineHandlerProducedTooLate) {
    // An inline handler holds the reactor, so no sweep can run while it works; its lateness can
    // only be noticed when it returns. The peer must still see the deadline rather than the answer.
    start_server(0, 0, [](Http2Server& server) {
        server.route("/deadline/Inline", [](const GrpcRequest& request) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/Inline", "late", {{"grpc-timeout", "50m"}}));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), DEADLINE_EXCEEDED);
    EXPECT_EQ(server().deadline_exceeded_count(), 1U);
}

TEST_F(Http2CallDeadlineTest, TellsAPooledHandlerItsCallIsOver) {
    // The cooperative half: a handler that watches its context stops early instead of finishing
    // work nobody will read. It is not interrupted -- it checks -- which is what the issue asks
    // for.
    std::atomic<bool> saw_cancelled{false};
    std::atomic<bool> saw_deadline{false};
    start_server(0, 1, [&saw_cancelled, &saw_deadline](Http2Server& server) {
        server.route("/deadline/Watch",
                     [&saw_cancelled, &saw_deadline](const GrpcRequest& request) {
                         if (request.context != nullptr) {
                             saw_deadline = request.context->has_deadline();
                             // Bounded so a case that never cancels fails instead of hanging the
                             // pool.
                             for (int i = 0; i < 400 && !request.context->cancelled(); ++i) {
                                 std::this_thread::sleep_for(std::chrono::milliseconds(5));
                             }
                             saw_cancelled = request.context->cancelled();
                         }
                         GrpcReply reply;
                         reply.message = request.message;
                         return reply;
                     });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/Watch", "watch", {{"grpc-timeout", "80m"}}));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), DEADLINE_EXCEEDED);
    EXPECT_TRUE(eventually([&saw_cancelled] { return saw_cancelled.load(); }, 3000));
    EXPECT_TRUE(saw_deadline.load());
    // The handler returned on its own before its answer could be useful, and either way that answer
    // is not written: the stream was answered when the deadline passed.
    EXPECT_EQ(server().deadline_exceeded_count(), 1U);
}

TEST_F(Http2CallDeadlineTest, FallsBackToTheConfiguredDefaultDeadline) {
    // No `grpc-timeout` at all: the endpoint's own budget is what bounds the call. Off by default,
    // so this is the case that proves the key has teeth.
    start_server(100, 1, [](Http2Server& server) {
        server.route("/deadline/Default", [](const GrpcRequest& request) {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/Default", "default"));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), DEADLINE_EXCEEDED);
    EXPECT_EQ(server().deadline_exceeded_count(), 1U);
}

TEST_F(Http2CallDeadlineTest, LeavesACallWithoutAnyDeadlineAlone) {
    // Neither a header nor a default: no budget, no context, no sweep entry -- the shape every call
    // had before deadlines existed, and the one a default-off deployment keeps.
    std::atomic<bool> had_context{true};
    start_server(0, 0, [&had_context](Http2Server& server) {
        server.route("/deadline/None", [&had_context](const GrpcRequest& request) {
            had_context = request.context != nullptr;
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/None", "plain"));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), OK);
    EXPECT_FALSE(had_context.load());
    EXPECT_EQ(server().deadline_exceeded_count(), 0U);
}

TEST_F(Http2CallDeadlineTest, CancelsTheContextWhenThePeerResetsTheStream) {
    // A peer that resets a stream is saying it no longer wants the answer. A handler watching its
    // context learns that from the reset rather than from a deadline, which is the other half of
    // what a handler can observe.
    std::atomic<bool> saw_cancelled{false};
    start_server(0, 1, [&saw_cancelled](Http2Server& server) {
        server.route("/deadline/Reset", [&saw_cancelled](const GrpcRequest& request) {
            if (request.context != nullptr) {
                for (int i = 0; i < 400 && !request.context->cancelled(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                saw_cancelled = request.context->cancelled();
            }
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    // A budget long enough that only the reset can be what cancels it.
    ASSERT_TRUE(peer.call("/deadline/Reset", "reset", {{"grpc-timeout", "8000m"}}));
    ASSERT_TRUE(eventually([this] { return server().offloaded_call_count() == 1U; }, 2000));
    ASSERT_TRUE(peer.send(::tinyrpc::http2::internal::make_rst_stream(
        1, ::tinyrpc::http2::internal::FrameError::Cancel)));

    EXPECT_TRUE(eventually([&saw_cancelled] { return saw_cancelled.load(); }, 3000));
    EXPECT_EQ(server().deadline_exceeded_count(), 0U);
}

TEST_F(Http2CallDeadlineTest, RefusesAMalformedGrpcTimeout) {
    // A peer that wrote a deadline and got it wrong meant to bound the call; running it unbounded
    // would silently unbound a call the peer already gave up on.
    std::atomic<bool> ran{false};
    start_server(0, 0, [&ran](Http2Server& server) {
        server.route("/deadline/Bad", [&ran](const GrpcRequest& request) {
            ran = true;
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    ASSERT_TRUE(peer.call("/deadline/Bad", "bad", {{"grpc-timeout", "10x"}}));
    EXPECT_TRUE(peer.pump_until([&peer] { return peer.grpc_status(1) != -1; }, 2000));

    EXPECT_EQ(peer.grpc_status(1), INVALID_ARGUMENT);
    EXPECT_FALSE(ran.load());
}

TEST_F(Http2CallDeadlineTest, TheApplierMovesTheDefaultDeadline) {
    // The key is the reason the fallback can be turned on without a restart, so it is checked where
    // an operator would meet it: a value through the applier, and the server's option afterwards.
    start_server(0, 0);
    tinyrpc::governance::ConfigApplier applier;
    tinyrpc::governance::internal::attach_call_deadline(applier, server());

    std::map<std::string, std::string> config{{"http2.default_call_deadline_ms", "250"}};
    (void)applier.apply(1, config);
    EXPECT_EQ(server().default_call_deadline_ms(), 250U);

    // Out of range rather than silently clamped: an operator who wrote a deadline above the cap
    // should see that it did not take, which is the value staying where it was.
    std::map<std::string, std::string> too_big{{"http2.default_call_deadline_ms", "999999999999"}};
    (void)applier.apply(2, too_big);
    EXPECT_EQ(server().default_call_deadline_ms(), 250U);

    // The key is a fallback, not a bound on the peer: zero still turns it off.
    std::map<std::string, std::string> off{{"http2.default_call_deadline_ms", "0"}};
    (void)applier.apply(3, off);
    EXPECT_EQ(server().default_call_deadline_ms(), 0U);
    EXPECT_EQ(applier.adopter_count(), 1U);
}

}  // namespace
