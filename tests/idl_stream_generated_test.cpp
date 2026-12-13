// Streaming, generated end to end: idlc turns tests/data/chat.idl into stubs, and this
// test drives the generated client through the RpcClient facade against a generated
// dispatcher on a real server. What it proves is the part that used to be missing -- a
// stream that goes through the same chain as a unary call and is described by the same
// IDL -- rather than the frame level behaviour streaming_test.cpp already covers.
#include "chat.idl.client.hpp"
#include "chat.idl.hpp"
#include "chat.idl.server.hpp"

#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using demo::chat::ChatService;
using demo::chat::ChatServiceClient;
using demo::chat::ChatServiceDispatcher;
using demo::chat::Line;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::idl::MessageStream;
using tinyrpc::idl::Schema;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcServer;

std::string load_idl() {
    std::ifstream stream(TINYRPC_TEST_CHAT_IDL_PATH, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

// A handler for each of the four kinds, written the way a user would: the typed helpers
// on the dispatcher do the codec work, and the loop is the only thing that differs.
class ChatServiceImpl final : public ChatService {
public:
    explicit ChatServiceImpl(const Schema& schema) : schema_(schema) {}

    Expected<Line> Single(const Line& request) override {
        Line response;
        response.text = "single:" + request.text;
        return response;
    }

    // Bytes both ways: echo every line until the caller half closes.
    Expected<void> Both(MessageStream& stream) override {
        Line line;
        for (;;) {
            const Expected<bool> received = ChatServiceDispatcher::recv_Both(schema_, stream, line);
            if (!received) {
                return received.error();
            }
            if (!received.value()) {
                return tinyrpc::make_ok();
            }
            Line answer;
            answer.text = line.text + "!";
            const Expected<void> sent = ChatServiceDispatcher::send_Both(schema_, stream, answer);
            if (!sent) {
                return sent.error();
            }
        }
    }

    // Client streams its request, server answers once: the count is the answer.
    Expected<void> Upload(MessageStream& stream) override {
        Line line;
        int count = 0;
        for (;;) {
            const Expected<bool> received =
                ChatServiceDispatcher::recv_Upload(schema_, stream, line);
            if (!received) {
                return received.error();
            }
            if (!received.value()) {
                break;
            }
            ++count;
        }
        Line answer;
        answer.text = "uploaded:" + std::to_string(count);
        return ChatServiceDispatcher::send_Upload(schema_, stream, answer);
    }

    // Server streams its answer for one request. The interface is a plain virtual, so a
    // method that streams only its response is still just a stream handler: it reads the
    // first message -- which rode with the open -- and writes the rest.
    Expected<void> Feed(MessageStream& stream) override {
        Line first;
        const Expected<bool> received = ChatServiceDispatcher::recv_Feed(schema_, stream, first);
        if (!received) {
            return received.error();
        }
        if (!received.value()) {
            return tinyrpc::make_ok();
        }
        for (int index = 0; index < 3; ++index) {
            Line line;
            line.text = first.text + "#" + std::to_string(index);
            line.index = index;
            const Expected<void> sent = ChatServiceDispatcher::send_Feed(schema_, stream, line);
            if (!sent) {
                return sent.error();
            }
        }
        return tinyrpc::make_ok();
    }

private:
    const Schema& schema_;
};

class StreamGeneratedTest : public ::testing::Test {
protected:
    void SetUp() override {
        const Expected<void> parsed = tinyrpc::idl::parse_idl(load_idl(), schema_);
        ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));
        service_ = std::make_unique<ChatServiceImpl>(schema_);
        dispatcher_ = std::make_unique<ChatServiceDispatcher>(*service_, schema_);

        RpcServer::Options options;
        // A stream handler blocks between messages, so the server refuses to register a
        // streaming service without workers; this is the configuration that makes it legal.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(1, options);
        // One registration covers the unary and the streaming methods of the service.
        ASSERT_TRUE(dispatcher_->register_with(*server_).has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        server_->start_background();

        ASSERT_TRUE(client_.add_node("chat", "127.0.0.1", server_->port()).has_value());
    }

    void TearDown() override {
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    ChatServiceClient make_client() {
        auto call = [this](std::string_view service, std::string_view method, BufferView request) {
            return client_.call(service, method, request);
        };
        return ChatServiceClient(call, client_.stream_opener(), schema_);
    }

    Schema schema_;
    std::unique_ptr<ChatServiceImpl> service_;
    std::unique_ptr<ChatServiceDispatcher> dispatcher_;
    std::unique_ptr<RpcServer> server_;
    RpcClient client_;
};

TEST_F(StreamGeneratedTest, UnaryMethodStillWorksNextToStreams) {
    ChatServiceClient stub = make_client();
    Line request;
    request.text = "hello";
    const Expected<Line> response = stub.Single(request);
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response.value().text, "single:hello");
}

// The whole point of the generated client: open through the facade, then loop over typed
// messages without touching a frame.
TEST_F(StreamGeneratedTest, EchoesBothWays) {
    ChatServiceClient stub = make_client();

    // Both sides stream, so the open carries no first message: the caller sends it.
    Expected<std::unique_ptr<MessageStream>> opened = stub.open_Both();
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<MessageStream> stream = std::move(opened.value());

    Line first;
    first.text = "one";
    ASSERT_TRUE(stub.send_Both(*stream, first).has_value());
    Line answer;
    ASSERT_TRUE(stub.recv_Both(*stream, answer).value());
    EXPECT_EQ(answer.text, "one!");

    Line second;
    second.text = "two";
    ASSERT_TRUE(stub.send_Both(*stream, second).has_value());
    ASSERT_TRUE(stub.recv_Both(*stream, answer).value());
    EXPECT_EQ(answer.text, "two!");

    // Half close: the handler's loop ends and the stream finishes cleanly.
    ASSERT_TRUE(stream->finish().has_value());
    const Expected<bool> ended = stub.recv_Both(*stream, answer);
    ASSERT_TRUE(ended.has_value());
    EXPECT_FALSE(ended.value());
}

// A client that streams its request opens without a first message, sends, closes its side
// and reads the single answer the server wrote.
TEST_F(StreamGeneratedTest, StreamsTheRequestAndReadsOneAnswer) {
    ChatServiceClient stub = make_client();
    Expected<std::unique_ptr<MessageStream>> opened = stub.open_Upload();
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<MessageStream> stream = std::move(opened.value());

    for (int index = 0; index < 4; ++index) {
        Line line;
        line.text = "line";
        line.index = index;
        ASSERT_TRUE(stub.send_Upload(*stream, line).has_value());
    }
    ASSERT_TRUE(stream->finish().has_value());

    Line answer;
    ASSERT_TRUE(stub.recv_Upload(*stream, answer).value());
    EXPECT_EQ(answer.text, "uploaded:4");
}

// A unary request whose answer streams: the request rides with the open, the loop reads
// until the server ends the stream.
TEST_F(StreamGeneratedTest, ReadsEveryMessageOfAStreamedAnswer) {
    ChatServiceClient stub = make_client();
    Line request;
    request.text = "tick";

    Expected<std::unique_ptr<MessageStream>> opened = stub.open_Feed(request);
    ASSERT_TRUE(opened.has_value());
    std::unique_ptr<MessageStream> stream = std::move(opened.value());

    int seen = 0;
    for (;;) {
        Line line;
        const Expected<bool> received = stub.recv_Feed(*stream, line);
        ASSERT_TRUE(received.has_value());
        if (!received.value()) {
            break;
        }
        EXPECT_EQ(line.text, "tick#" + std::to_string(seen));
        EXPECT_EQ(line.index, seen);
        ++seen;
    }
    EXPECT_EQ(seen, 3);
}

// A method the dispatcher does not know still answers, and answers with a status rather
// than a hang. The open itself cannot refuse: the peer learns the method name only when the
// start frame arrives, so the refusal comes back on the first receive.
TEST_F(StreamGeneratedTest, UnknownStreamMethodIsRefused) {
    Expected<tinyrpc::rpc::RpcClient::ClientStream> opened =
        client_.open_stream("ChatService", "Missing");
    ASSERT_TRUE(opened.has_value());
    tinyrpc::rpc::RpcClient::ClientStream stream = std::move(opened.value());
    tinyrpc::Buffer answer;
    const Expected<bool> received = stream.recv(answer);
    ASSERT_FALSE(received.has_value());
    EXPECT_EQ(received.error(), ErrorCode::METHOD_NOT_FOUND);
}

}  // namespace
