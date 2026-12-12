#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

std::string_view view_of(const Buffer& buffer) {
    return std::string_view(reinterpret_cast<const char*>(buffer.data()), buffer.size());
}

// A stream service that answers every message with a prefix, so a reply says which stream
// and which message it belongs to. It ends when the peer half closes, which is the shape a
// request and answer stream has.
class EchoStreamService {
public:
    void attach(RpcServer& server, std::string name = "Echo") {
        const Expected<void> registered =
            server.register_stream_service(std::move(name), [this](RpcServer::ServerStream stream) {
                Buffer incoming;
                for (;;) {
                    const Expected<bool> next = stream.recv(incoming);
                    if (!next) {
                        ++failed_reads_;
                        last_failure_ = next.error();
                        (void)stream.fail(next.error());
                        return;
                    }
                    if (!next.value()) {
                        break;
                    }
                    Buffer reply;
                    reply.append(std::string_view("echo:"));
                    reply.append(incoming.view());
                    if (!stream.send(reply.view())) {
                        ++failed_writes_;
                        return;
                    }
                }
                (void)stream.finish();
                ++finished_;
            });
        registered_.store(registered.has_value());
    }

    bool registered() const { return registered_.load(); }
    int finished() const { return finished_.load(); }
    int failed_reads() const { return failed_reads_.load(); }
    int failed_writes() const { return failed_writes_.load(); }
    ErrorCode last_failure() const { return last_failure_.load(); }

private:
    std::atomic<bool> registered_{false};
    std::atomic<int> finished_{0};
    std::atomic<int> failed_reads_{0};
    std::atomic<int> failed_writes_{0};
    std::atomic<ErrorCode> last_failure_{ErrorCode::OK};
};

class RpcStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        // A stream handler blocks between messages, so it needs a worker of its own.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, options);
        echo_.attach(*server_);
        ASSERT_TRUE(echo_.registered());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    EchoStreamService echo_;
    // What the handler saw when it was woken by something other than a message.
    std::atomic<ErrorCode> observed_{ErrorCode::OK};
    EpollReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(RpcStreamTest, AnswersEveryMessageOfAStream) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer payload;
    for (const char* word : {"one", "two", "three"}) {
        payload.clear();
        payload.append(std::string_view(word));
        ASSERT_TRUE(stream.send(payload.view()).has_value());
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
        ASSERT_TRUE(next.value());
        EXPECT_EQ(view_of(answer), std::string("echo:") + word);
    }

    // Half closing lets the handler fall out of its loop, and the END it writes is what
    // tells the caller the stream is over rather than merely quiet.
    ASSERT_TRUE(stream.finish().has_value());
    Buffer answer;
    const Expected<bool> end = stream.recv(answer);
    ASSERT_TRUE(end.has_value()) << std::string(tinyrpc::to_string(end.error()));
    EXPECT_FALSE(end.value());
    EXPECT_EQ(echo_.finished(), 1);
}

TEST_F(RpcStreamTest, SendsTheStartPayloadAsTheFirstMessage) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Buffer first;
    first.append(std::string_view("hello"));
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat", first.view());
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
    ASSERT_TRUE(next.value());
    EXPECT_EQ(view_of(answer), "echo:hello");
}

TEST_F(RpcStreamTest, KeepsTwoStreamsOnOneConnectionApart) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened_first = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_first.has_value());
    RpcChannel::Stream first = std::move(opened_first.value());
    Expected<RpcChannel::Stream> opened_second = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_second.has_value());
    RpcChannel::Stream second = std::move(opened_second.value());

    Buffer payload;
    payload.append(std::string_view("a"));
    ASSERT_TRUE(first.send(payload.view()).has_value());
    payload.clear();
    payload.append(std::string_view("b"));
    ASSERT_TRUE(second.send(payload.view()).has_value());

    // The answers come back in the order they were asked for, but each on its own stream:
    // the id on every frame is what keeps them apart.
    Buffer answer;
    ASSERT_TRUE(first.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:a");
    answer.clear();
    ASSERT_TRUE(second.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:b");

    // One stream ending leaves the other open.
    ASSERT_TRUE(first.finish().has_value());
    ASSERT_TRUE(first.recv(answer).has_value());
    payload.clear();
    payload.append(std::string_view("c"));
    ASSERT_TRUE(second.send(payload.view()).has_value());
    answer.clear();
    ASSERT_TRUE(second.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:c");
}

TEST_F(RpcStreamTest, DeliversTheMessagesAHandlerWroteBeforeItFailed) {
    const Expected<void> registered =
        server_->register_stream_service("Burst", [](RpcServer::ServerStream stream) {
            for (const char* chunk : {"1", "2", "3"}) {
                Buffer payload;
                payload.append(std::string_view(chunk));
                if (!stream.send(payload.view())) {
                    return;
                }
            }
            (void)stream.fail(ErrorCode::OVERLOADED);
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Burst", "Read");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    // Everything the handler wrote arrives before the verdict: the END frame is written
    // after those messages on the same socket, so the order on the wire is the order the
    // caller reads.
    for (const char* expected : {"1", "2", "3"}) {
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
        ASSERT_TRUE(next.value());
        EXPECT_EQ(view_of(answer), expected);
    }
    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::OVERLOADED);
}

TEST_F(RpcStreamTest, EndsTheStreamWhenTheHandlerReturns) {
    const Expected<void> registered =
        server_->register_stream_service("Once", [](RpcServer::ServerStream stream) {
            Buffer payload;
            payload.append(std::string_view("only"));
            (void)stream.send(payload.view());
            // Returning without finish() ends the stream with OK: a generator that produced
            // all it had is a completed stream, not a broken one.
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Once", "Read");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    ASSERT_TRUE(stream.recv(answer).value());
    EXPECT_EQ(view_of(answer), "only");
    answer.clear();
    const Expected<bool> end = stream.recv(answer);
    ASSERT_TRUE(end.has_value()) << std::string(tinyrpc::to_string(end.error()));
    EXPECT_FALSE(end.value());
}

TEST_F(RpcStreamTest, ReportsAStreamServiceThatIsNotRegistered) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Missing", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(RpcStreamTest, RefusesAUnaryServiceAsAStream) {
    const Expected<void> registered = server_->register_service(
        "Plain", [](std::string_view, BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Plain", "Call");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::METHOD_NOT_FOUND);
}

TEST_F(RpcStreamTest, WakesTheHandlerWhenTheCallerCancels) {
    const Expected<void> registered =
        server_->register_stream_service("Waiting", [this](RpcServer::ServerStream stream) {
            Buffer incoming;
            const Expected<bool> next = stream.recv(incoming);
            observed_.store(next.has_value() ? ErrorCode::OK : next.error());
            (void)stream.fail(next.has_value() ? ErrorCode::INTERNAL_ERROR : next.error());
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Waiting", "Hold");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());
    stream.cancel();

    // The cancel travels as a frame, so the handler notices it on its own thread; the test
    // waits for it rather than assuming an order.
    for (int attempt = 0; attempt < 200 && observed_.load() == ErrorCode::OK; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(observed_.load(), ErrorCode::RPC_CANCELLED);
}

TEST_F(RpcStreamTest, StopsTheCallerAtItsDeadline) {
    const Expected<void> registered =
        server_->register_stream_service("Quiet", [](RpcServer::ServerStream stream) {
            Buffer incoming;
            (void)stream.recv(incoming);
            (void)stream.finish();
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 2000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Quiet", "Hold", BufferView{}, 200);
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::DEADLINE_EXCEEDED);
}

TEST_F(RpcStreamTest, CapsTheStreamsOneConnectionMayHold) {
    const Expected<void> registered =
        server_->register_stream_service("Held", [](RpcServer::ServerStream stream) {
            Buffer incoming;
            (void)stream.recv(incoming);
            (void)stream.finish();
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    std::vector<RpcChannel::Stream> open;
    for (std::size_t index = 0; index < tinyrpc::RPC_STREAM_MAX_PER_CONNECTION; ++index) {
        Expected<RpcChannel::Stream> opened = channel.open_stream("Held", "Hold");
        ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
        open.push_back(std::move(opened.value()));
    }
    const Expected<RpcChannel::Stream> refused = channel.open_stream("Held", "Hold");
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::OVERLOADED);
}

TEST_F(RpcStreamTest, RefusesMessagesOnceTheStreamIsOver) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    ASSERT_TRUE(stream.finish().has_value());
    Buffer payload;
    payload.append(std::string_view("late"));
    const Expected<void> sent = stream.send(payload.view());
    ASSERT_FALSE(sent.has_value());
    EXPECT_EQ(sent.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(RpcStreamTest, RefusesAStreamServiceOnAServerWithoutWorkers) {
    RpcServer single(reactor_);
    const Expected<void> registered = single.register_stream_service(
        "Echo", [](RpcServer::ServerStream stream) { (void)stream.finish(); });
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
