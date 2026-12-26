// The dedup key a caller sends, and the answer the server replays for it: the two halves of the
// idempotency contract as the facade sees them. The wire tag and the server-side link already
// existed; what did not was a way for a facade call to put a key on the frame, which left the
// link reachable only by whoever assembled a channel by hand.
#include "tinyrpc/rpc/rpc_client.hpp"

#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/idempotency.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::CallOptions;
using tinyrpc::rpc::IdempotencyStore;
using tinyrpc::rpc::make_idempotency_interceptor;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcServer;

std::string key_of(char fill) {
    return std::string(tinyrpc::codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE, fill);
}

std::string text_of(const Expected<Buffer>& value) {
    const tinyrpc::BufferView view = value->view();
    return std::string(reinterpret_cast<const char*>(view.data()), view.size());
}

// A handler that answers how many times it has actually run, so a replay is visible as a
// repeated answer rather than as an inference.
class RpcClientIdempotencyTest : public ::testing::Test {
protected:
    void SetUp() override {
        store_ = std::make_shared<IdempotencyStore>();
        RpcServer::Options options;
        options.interceptors.add(make_idempotency_interceptor(store_));
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));

        const Expected<void> registered = server_->register_service(
            "Counter",
            [this](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
                if (method != "Next") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                (void)request;
                Buffer response;
                const int running = ++ran_;
                const std::string text = std::to_string(running);
                response.append(std::string_view(text));
                return response;
            });
        ASSERT_TRUE(registered.has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });

        client_ = std::make_unique<RpcClient>();
        ASSERT_TRUE(client_->add_node("counter", "127.0.0.1", server_->port()).has_value());
    }

    void TearDown() override {
        client_.reset();
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::shared_ptr<IdempotencyStore> store_;
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::unique_ptr<RpcClient> client_;
    std::thread loop_;
    std::atomic<int> ran_{0};
};

// The point of the key: the second call reads the first answer and the handler does not run.
TEST_F(RpcClientIdempotencyTest, ARepeatedKeyReadsTheFirstAnswer) {
    CallOptions options;
    options.idempotency_key = key_of('a');

    const Buffer request;
    const Expected<Buffer> first = client_->call("Counter", "Next", request.view(), options);
    ASSERT_TRUE(first.has_value());
    const Expected<Buffer> second = client_->call("Counter", "Next", request.view(), options);
    ASSERT_TRUE(second.has_value());

    EXPECT_EQ(text_of(first), text_of(second));
    EXPECT_EQ(ran_.load(), 1);
}

// A different key is a different call, and the handler runs again: the key names the request
// identity, not the service.
TEST_F(RpcClientIdempotencyTest, ADifferentKeyRunsTheHandlerAgain) {
    CallOptions first_options;
    first_options.idempotency_key = key_of('a');
    CallOptions second_options;
    second_options.idempotency_key = key_of('b');

    const Buffer request;
    const Expected<Buffer> first = client_->call("Counter", "Next", request.view(), first_options);
    ASSERT_TRUE(first.has_value());
    const Expected<Buffer> second =
        client_->call("Counter", "Next", request.view(), second_options);
    ASSERT_TRUE(second.has_value());

    EXPECT_NE(text_of(first), text_of(second));
    EXPECT_EQ(ran_.load(), 2);
}

// A short key is refused here rather than truncated to the wire width, because a truncated key
// makes two different calls look like the same one.
TEST_F(RpcClientIdempotencyTest, AKeyOfTheWrongWidthIsRefusedBeforeTheWire) {
    CallOptions options;
    options.idempotency_key =
        std::string(tinyrpc::codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE - 1, 'a');
    CallOptions too_long;
    too_long.idempotency_key =
        std::string(tinyrpc::codec::RPC_METADATA_IDEMPOTENCY_KEY_SIZE + 1, 'a');

    const Buffer request;
    const Expected<Buffer> short_key = client_->call("Counter", "Next", request.view(), options);
    const Expected<Buffer> long_key = client_->call("Counter", "Next", request.view(), too_long);

    ASSERT_FALSE(short_key.has_value());
    EXPECT_EQ(short_key.error(), ErrorCode::INVALID_ARGUMENT);
    ASSERT_FALSE(long_key.has_value());
    EXPECT_EQ(long_key.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(ran_.load(), 0);
}

// Without a key the call goes out as it always did, and the server has nothing to dedup on.
TEST_F(RpcClientIdempotencyTest, ACallWithoutAKeyIsNeverDeduped) {
    const Buffer request;
    const Expected<Buffer> first = client_->call("Counter", "Next", request.view());
    const Expected<Buffer> second = client_->call("Counter", "Next", request.view());

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(text_of(first), text_of(second));
    EXPECT_EQ(ran_.load(), 2);
}

// `repeatable` alone licenses a repeat; it does not dedup, so a call that declares it still runs
// the handler each time it is made.
TEST_F(RpcClientIdempotencyTest, RepeatableAloneDoesNotDedup) {
    CallOptions options;
    options.repeatable = true;

    const Buffer request;
    const Expected<Buffer> first = client_->call("Counter", "Next", request.view(), options);
    const Expected<Buffer> second = client_->call("Counter", "Next", request.view(), options);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(text_of(first), text_of(second));
    EXPECT_EQ(ran_.load(), 2);
}

// The async path carries the same declaration: the key survives the deferred attempt.
TEST_F(RpcClientIdempotencyTest, TheAsyncCallCarriesTheKeyToo) {
    CallOptions options;
    options.idempotency_key = key_of('c');

    const Buffer request;
    std::future<Expected<Buffer>> first =
        client_->call_async("Counter", "Next", request.view(), options);
    const Expected<Buffer> first_answer = first.get();
    ASSERT_TRUE(first_answer.has_value());

    std::future<Expected<Buffer>> second =
        client_->call_async("Counter", "Next", request.view(), options);
    const Expected<Buffer> second_answer = second.get();
    ASSERT_TRUE(second_answer.has_value());

    EXPECT_EQ(text_of(first_answer), text_of(second_answer));
    EXPECT_EQ(ran_.load(), 1);
}

// The async path refuses a bad key the same way, before it borrows a connection.
TEST_F(RpcClientIdempotencyTest, TheAsyncCallRefusesABadKey) {
    CallOptions options;
    options.idempotency_key = std::string(1, 'a');

    const Buffer request;
    std::future<Expected<Buffer>> answer =
        client_->call_async("Counter", "Next", request.view(), options);
    const Expected<Buffer> value = answer.get();

    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(value.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(ran_.load(), 0);
}

}  // namespace
