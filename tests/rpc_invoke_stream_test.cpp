// The adapter half on its own: a stream the server did not accept itself, handed to a
// registered streaming service. No HTTP/2 here -- a transport double stands in -- so a failure
// points at `invoke_stream` and not at the endpoint.
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <functional>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/message_stream.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::idl::MessageStream;
using tinyrpc::rpc::RpcServer;

// A transport with nothing behind it: the caller decides what arrives and reads what was sent.
// The handler answers on a worker, so the two sides share every field under one lock instead of
// trusting the read to land between writes.
class FakeStream final : public MessageStream {
public:
    void push(Buffer message) {
        const std::lock_guard<std::mutex> guard(mutex_);
        incoming_.push_back(std::move(message));
    }

    Expected<bool> recv(Buffer& out) override {
        const std::lock_guard<std::mutex> guard(mutex_);
        if (incoming_.empty()) {
            return false;
        }
        out = std::move(incoming_.front());
        incoming_.erase(incoming_.begin());
        return true;
    }

    Expected<void> send(BufferView payload) override {
        const std::lock_guard<std::mutex> guard(mutex_);
        sent_.emplace_back(payload.as_string_view());
        return tinyrpc::make_ok();
    }

    Expected<void> finish() override {
        const std::lock_guard<std::mutex> guard(mutex_);
        finished_ = true;
        return tinyrpc::make_ok();
    }

    Expected<void> fail(ErrorCode error) override {
        const std::lock_guard<std::mutex> guard(mutex_);
        finished_ = true;
        failure_ = error;
        return tinyrpc::make_ok();
    }

    [[nodiscard]] bool finished() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return finished_;
    }

    [[nodiscard]] std::size_t sent_count() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return sent_.size();
    }

    [[nodiscard]] std::string sent_at(std::size_t index) const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return index < sent_.size() ? sent_[index] : std::string();
    }

    [[nodiscard]] ErrorCode failure() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return failure_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<Buffer> incoming_;
    std::vector<std::string> sent_;
    bool finished_ = false;
    ErrorCode failure_ = ErrorCode::OK;
};

class InvokeStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(1, options);
        ASSERT_TRUE(
            server_
                ->register_stream_service("Streams.Server",
                                          [](RpcServer::ServerStream stream) {
                                              Buffer request;
                                              const Expected<bool> received = stream.recv(request);
                                              if (!received.has_value() || !received.value()) {
                                                  (void)stream.finish();
                                                  return;
                                              }
                                              for (int index = 0; index < 3; ++index) {
                                                  const std::string answer =
                                                      std::string("frame:") + std::to_string(index);
                                                  if (!stream.send(BufferView(answer))) {
                                                      return;
                                                  }
                                              }
                                              (void)stream.finish();
                                          })
                .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        server_->start_background();
    }

    void TearDown() override { server_->stop(); }

    std::unique_ptr<RpcServer> server_;
};

// The handler runs on a worker, so the case waits for it instead of assuming it has run.
bool eventually(const std::function<bool()>& predicate, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

TEST_F(InvokeStreamTest, RunsTheHandlerOverTheProvidedStream) {
    auto transport = std::make_shared<FakeStream>();
    Buffer message;
    message.append(std::string_view("hello"));
    transport->push(std::move(message));
    ASSERT_TRUE(server_->invoke_stream("Streams.Server", "Watch", transport).has_value());
    ASSERT_TRUE(eventually([&] { return transport->finished(); }));
    ASSERT_EQ(transport->sent_count(), 3U);
    EXPECT_EQ(transport->sent_at(0), "frame:0");
    EXPECT_EQ(transport->sent_at(2), "frame:2");
    EXPECT_EQ(transport->failure(), ErrorCode::OK);
}

TEST_F(InvokeStreamTest, RefusesAServiceItDoesNotAnswer) {
    auto transport = std::make_shared<FakeStream>();
    const Expected<void> admitted = server_->invoke_stream("Streams.Missing", "Watch", transport);
    ASSERT_FALSE(admitted.has_value());
    EXPECT_EQ(admitted.error(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(InvokeStreamTest, RefusesAServiceThatDoesNotStream) {
    ASSERT_TRUE(server_
                    ->register_service(
                        "Plain.Call",
                        [](std::string_view, BufferView) { return Expected<Buffer>(Buffer{}); })
                    .has_value());
    auto transport = std::make_shared<FakeStream>();
    const Expected<void> admitted = server_->invoke_stream("Plain.Call", "Call", transport);
    ASSERT_FALSE(admitted.has_value());
    EXPECT_EQ(admitted.error(), ErrorCode::NOT_SUPPORTED);
}

TEST_F(InvokeStreamTest, RefusesNullTransport) {
    const Expected<void> admitted =
        server_->invoke_stream("Streams.Server", "Watch", std::shared_ptr<MessageStream>{});
    ASSERT_FALSE(admitted.has_value());
    EXPECT_EQ(admitted.error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
