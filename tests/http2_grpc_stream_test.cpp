// The step between "a DATA frame arrived" and "a handler has messages": an HTTP/2 stream is
// handed to a handler that reads messages one at a time and writes answers as it goes. The frame
// boundaries are the peer's choice, so the handler must never see them: two messages in one frame
// are two reads, and one message across two frames is one read.
//
// The other half of that contract is the half-close. END_STREAM ends the peer's sending and not
// the call -- a server-streaming handler answers after its caller has finished -- so these cases
// drive the wire by hand rather than through a client that always closes what it opened.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <cstddef>
#include <memory>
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
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;

namespace raw_h2 = ::tinyrpc::http2::internal;

// One message as the endpoint writes it: the five byte prefix and the payload.
std::string grpc_message(std::string_view payload) {
    return tinyrpc::http2::encode_grpc_message(BufferView(payload));
}

// Everything the endpoint sent on a stream, split back into messages. The prefix is decoded here
// rather than in a helper, because reading it is the thing under test's counterpart: a handler
// writes messages and the peer is the one that sees frames.
std::vector<std::string> messages_on(const tinyrpc::test::RawH2Peer& peer,
                                     std::uint32_t stream_id) {
    std::string joined;
    for (const auto& frame : peer.frames()) {
        if (frame.type == raw_h2::FrameType::Data && frame.stream_id == stream_id) {
            joined.append(frame.payload);
        }
    }
    std::vector<std::string> messages;
    std::size_t offset = 0;
    while (joined.size() - offset >= tinyrpc::http2::GRPC_PREFIX_SIZE) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(joined.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(bytes[1]) << 24U) |
                                   (static_cast<std::size_t>(bytes[2]) << 16U) |
                                   (static_cast<std::size_t>(bytes[3]) << 8U) |
                                   static_cast<std::size_t>(bytes[4]);
        if (joined.size() - offset - tinyrpc::http2::GRPC_PREFIX_SIZE < length) {
            break;
        }
        messages.emplace_back(joined, offset + tinyrpc::http2::GRPC_PREFIX_SIZE, length);
        offset += tinyrpc::http2::GRPC_PREFIX_SIZE + length;
    }
    return messages;
}

class GrpcStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        Http2Server::Options options;
        // recv() waits, so a streaming route runs on the pool: the reactor has one thread and
        // handing it a handler that blocks would stop the connection it belongs to.
        pool_ = std::make_shared<tinyrpc::ThreadPool>();
        ASSERT_TRUE(pool_->start().has_value());
        options.handler_pool = pool_;
        server_ = std::make_unique<Http2Server>(reactor_, options);
        server_->route("/unary/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        // A handler in the shape every case here wants: read until the peer is done, answer each
        // message as it arrives.
        server_->route_stream("/stream/Echo", [](tinyrpc::http2::GrpcStream stream) {
            Buffer message;
            for (;;) {
                auto got = stream.recv(message);
                if (!got.has_value()) {
                    (void)stream.fail(got.error());
                    return;
                }
                if (!got.value()) {
                    break;
                }
                const std::string answer = "ack:" + std::string(message.as_string_view());
                (void)stream.send(BufferView(answer));
                message.clear();
            }
            (void)stream.finish();
        });
        // Answers only after the peer has stopped sending, which is the shape of a server-streaming
        // call and the reason END_STREAM must not end the call.
        server_->route_stream("/stream/AfterHalfClose",
                              [](tinyrpc::http2::GrpcStream stream) {
                                  Buffer message;
                                  for (;;) {
                                      auto got = stream.recv(message);
                                      if (!got.has_value()) {
                                          (void)stream.fail(got.error());
                                          return;
                                      }
                                      if (!got.value()) {
                                          break;
                                      }
                                      message.clear();
                                  }
                                  (void)stream.send(BufferView(std::string("late-one")));
                                  (void)stream.send(BufferView(std::string("late-two")));
                                  (void)stream.finish();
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

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::vector<tinyrpc::FdGuard> socket_;
    std::thread loop_;
};

TEST_F(GrpcStreamTest, ReadsBothMessagesOfOneDataFrame) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/stream/Echo"));
    ASSERT_TRUE(peer->data(1, grpc_message("one") + grpc_message("two"), false));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 2U; }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 2U);
    EXPECT_EQ(replies[0], "ack:one");
    EXPECT_EQ(replies[1], "ack:two");

    ASSERT_TRUE(peer->data(1, {}, true));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcStreamTest, JoinsAMessageSplitAcrossTwoDataFrames) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/stream/Echo"));
    const std::string framed = grpc_message("split");
    ASSERT_TRUE(peer->data(1, std::string_view(framed.data(), 3), false));
    ASSERT_TRUE(peer->data(1, std::string_view(framed.data() + 3, framed.size() - 3), false));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 1U; }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "ack:split");
}

TEST_F(GrpcStreamTest, AnswersAfterThePeerHalfClosed) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/stream/AfterHalfClose"));
    ASSERT_TRUE(peer->data(1, grpc_message("bye"), true));
    ASSERT_TRUE(peer->pump_until([&] { return messages_on(*peer, 1).size() == 2U; }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 2U);
    EXPECT_EQ(replies[0], "late-one");
    EXPECT_EQ(replies[1], "late-two");
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), 0);
}

TEST_F(GrpcStreamTest, LeavesUnaryRoutesAlone) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->call("/unary/Echo", "hi"));
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    const std::vector<std::string> replies = messages_on(*peer, 1);
    ASSERT_EQ(replies.size(), 1U);
    EXPECT_EQ(replies[0], "echo:hi");
    EXPECT_EQ(peer->grpc_status(1), 0);
}

}  // namespace
