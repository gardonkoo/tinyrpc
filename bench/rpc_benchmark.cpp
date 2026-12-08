#include <benchmark/benchmark.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::EpollReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionPool;
using tinyrpc::rpc::ConnectionPoolOptions;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

constexpr std::size_t BENCHMARK_CONCURRENT_PAYLOAD_SIZE = 256;
constexpr std::uint32_t BENCHMARK_CALL_TIMEOUT_MS = 5000;

// One loopback server per benchmark process: reactor on its own thread, a raw
// echo service that returns the request payload unchanged.
class EchoServer {
public:
    EchoServer() {
        if (!reactor_.open().has_value()) {
            return;
        }
        const auto registered = server_.register_service(
            "Echo", [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(request);
                return response;
            });
        if (!registered.has_value()) {
            return;
        }
        if (!server_.start("127.0.0.1", 0).has_value()) {
            return;
        }
        started_ = true;
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    ~EchoServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    EchoServer(const EchoServer&) = delete;
    EchoServer& operator=(const EchoServer&) = delete;

    bool started() const noexcept { return started_; }

    std::uint16_t port() const noexcept { return server_.port(); }

private:
    EpollReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
    bool started_ = false;
};

EchoServer& echo_server() {
    static EchoServer server;
    return server;
}

Buffer make_payload(std::size_t size) {
    Buffer payload;
    payload.reserve(size);
    for (std::size_t index = 0; index < size; ++index) {
        payload.append_byte(static_cast<std::uint8_t>(index % 251));
    }
    return payload;
}

void report_payload(benchmark::State& state, std::size_t payload_size,
                    std::chrono::steady_clock::time_point started) {
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double calls = static_cast<double>(state.iterations());
    const double qps = seconds > 0.0 ? calls / seconds : 0.0;
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(payload_size) * 2);
    state.counters["payload_bytes"] = static_cast<double>(payload_size);
    // Measured over the loop itself instead of relying on counter flags, so the
    // number is directly calls / wall clock seconds.
    state.counters["qps"] = qps;
    if (state.threads() == 1) {
        state.counters["us_per_call"] = qps > 0.0 ? 1.0e6 / qps : 0.0;
    }
}

// One synchronous unary round trip per iteration: request -> frame -> reactor
// -> handler -> response frame -> client. Items per second is the QPS.
void bm_unary_echo(benchmark::State& state) {
    EchoServer& server = echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const std::size_t payload_size = static_cast<std::size_t>(state.range(0));
    const Buffer payload = make_payload(payload_size);
    RpcChannel channel("127.0.0.1", server.port(), BENCHMARK_CALL_TIMEOUT_MS);

    const auto warmup = channel.call("Echo", "Echo", payload.view());
    if (!warmup.has_value()) {
        state.SkipWithError("warmup call failed");
        return;
    }

    const auto started = std::chrono::steady_clock::now();
    for (auto _ : state) {
        const auto reply = channel.call("Echo", "Echo", payload.view());
        if (!reply.has_value()) {
            state.SkipWithError("echo call failed");
            break;
        }
        benchmark::DoNotOptimize(reply.value().size());
    }
    state.SetLabel(std::to_string(payload_size) + "B payload");
    report_payload(state, payload_size, started);
}
BENCHMARK(bm_unary_echo)
    ->Arg(16)
    ->Arg(256)
    ->Arg(4096)
    ->Arg(65536)
    ->Arg(524288)
    ->Arg(1048576)
    ->ArgName("payload_bytes");

// Same call through a pooled channel: exercises the lease acquire / release
// path and shows the overhead the pool adds on top of a raw channel.
void bm_unary_echo_pooled(benchmark::State& state) {
    EchoServer& server = echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const std::size_t payload_size = static_cast<std::size_t>(state.range(0));
    const Buffer payload = make_payload(payload_size);
    ConnectionPoolOptions options;
    options.max_connections = 8;
    ConnectionPool pool("127.0.0.1", server.port(), options);

    {
        auto warmup = pool.acquire();
        if (!warmup.has_value() || !warmup->call("Echo", "Echo", payload.view()).has_value()) {
            state.SkipWithError("pooled warmup call failed");
            return;
        }
    }

    const auto started = std::chrono::steady_clock::now();
    for (auto _ : state) {
        auto lease = pool.acquire();
        if (!lease.has_value()) {
            state.SkipWithError("failed to acquire a pooled channel");
            break;
        }
        const auto reply = lease->call("Echo", "Echo", payload.view());
        if (!reply.has_value()) {
            state.SkipWithError("pooled echo call failed");
            break;
        }
        benchmark::DoNotOptimize(reply.value().size());
    }
    state.SetLabel(std::to_string(payload_size) + "B payload, pool=8");
    report_payload(state, payload_size, started);
}
BENCHMARK(bm_unary_echo_pooled)->Arg(256)->Arg(4096)->Arg(65536)->ArgName("payload_bytes");

// Concurrent clients: every benchmark thread owns one channel (a channel is
// single threaded), so this measures how QPS scales with connection count.
void bm_unary_echo_concurrent(benchmark::State& state) {
    EchoServer& server = echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const Buffer payload = make_payload(BENCHMARK_CONCURRENT_PAYLOAD_SIZE);
    static thread_local std::unique_ptr<RpcChannel> channel;
    if (channel == nullptr) {
        channel =
            std::make_unique<RpcChannel>("127.0.0.1", server.port(), BENCHMARK_CALL_TIMEOUT_MS);
    }

    const auto warmup = channel->call("Echo", "Echo", payload.view());
    if (!warmup.has_value()) {
        state.SkipWithError("warmup call failed");
        return;
    }

    const auto started = std::chrono::steady_clock::now();
    for (auto _ : state) {
        const auto reply = channel->call("Echo", "Echo", payload.view());
        if (!reply.has_value()) {
            state.SkipWithError("concurrent echo call failed");
            break;
        }
        benchmark::DoNotOptimize(reply.value().size());
    }
    state.SetLabel(std::to_string(BENCHMARK_CONCURRENT_PAYLOAD_SIZE) + "B payload, " +
                   std::to_string(state.threads()) + " threads, qps is the sum over threads");
    report_payload(state, BENCHMARK_CONCURRENT_PAYLOAD_SIZE, started);
}
BENCHMARK(bm_unary_echo_concurrent)->ThreadRange(1, 8);

}  // namespace

BENCHMARK_MAIN();
