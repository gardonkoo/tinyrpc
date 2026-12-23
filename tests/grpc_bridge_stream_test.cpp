// The bridge on its own: a gRPC stream double handed to the service table. This is the half that
// decides which service a path names and what happens when it names none.
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/rpc/grpc_bridge.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::GrpcStream;
using tinyrpc::rpc::GrpcBridge;
using tinyrpc::rpc::RpcServer;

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

// What the stream wrote and how it ended, recorded instead of posted: the bridge's decision is
// what these cases are about, not the socket underneath it. The service answers on a worker, so
// the record is read under a lock rather than assumed to be quiescent.
class Wire {
public:
    void write(std::string payload) {
        const std::lock_guard<std::mutex> guard(mutex_);
        written_.push_back(std::move(payload));
    }

    void end(ErrorCode error) {
        const std::lock_guard<std::mutex> guard(mutex_);
        ended_ = error;
        ended_at_all_ = true;
    }

    [[nodiscard]] bool ended_at_all() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return ended_at_all_;
    }

    [[nodiscard]] ErrorCode ended() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return ended_;
    }

    [[nodiscard]] std::size_t written_count() const {
        const std::lock_guard<std::mutex> guard(mutex_);
        return written_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> written_;
    ErrorCode ended_ = ErrorCode::OK;
    bool ended_at_all_ = false;
};

class GrpcBridgeStreamTest : public ::testing::Test {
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
                                              (void)stream.send(BufferView(std::string("answer")));
                                              (void)stream.finish();
                                          })
                .has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        server_->start_background();
        bridge_ = std::make_unique<GrpcBridge>(*server_);
    }

    void TearDown() override { server_->stop(); }

    // One stream, its state kept so a case can push the request message the way the endpoint
    // would, and the two write paths pointed at `wire`.
    std::shared_ptr<GrpcStream::State> open(const std::string& path, Wire& wire) {
        auto state = std::make_shared<GrpcStream::State>();
        state->path = path;
        state->stream_id = 1;
        state->emit = [&wire](std::string payload) {
            wire.write(std::move(payload));
            return true;
        };
        state->end = [&wire](ErrorCode error) {
            wire.end(error);
            return true;
        };
        return state;
    }

    std::unique_ptr<RpcServer> server_;
    std::unique_ptr<GrpcBridge> bridge_;
};

TEST_F(GrpcBridgeStreamTest, SendsWhatTheServiceTableProduced) {
    Wire wire;
    auto state = open("/Streams.Server/Watch", wire);
    Buffer message;
    message.append(std::string_view("payload"));
    ASSERT_TRUE(state->push(message));
    bridge_->serve(GrpcStream(state));
    ASSERT_TRUE(eventually([&] { return wire.ended_at_all(); }));
    EXPECT_EQ(wire.ended(), ErrorCode::OK);
    EXPECT_GT(wire.written_count(), 0U);
}

TEST_F(GrpcBridgeStreamTest, EndsAStreamWhoseServiceIsUnknown) {
    Wire wire;
    auto state = open("/Streams.Missing/Watch", wire);
    bridge_->serve(GrpcStream(state));
    EXPECT_TRUE(wire.ended_at_all());
    EXPECT_EQ(wire.ended(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(GrpcBridgeStreamTest, EndsAStreamWhosePathIsNotAGrpcPath) {
    Wire wire;
    auto state = open("not-a-path", wire);
    bridge_->serve(GrpcStream(state));
    EXPECT_TRUE(wire.ended_at_all());
    EXPECT_EQ(wire.ended(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
