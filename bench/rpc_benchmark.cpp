#include <benchmark/benchmark.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/connection_pool.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include "allocation_counter.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionPool;
using tinyrpc::rpc::ConnectionPoolOptions;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

constexpr std::size_t BENCHMARK_CONCURRENT_PAYLOAD_SIZE = 256;
constexpr std::uint32_t BENCHMARK_CALL_TIMEOUT_MS = 5000;

// The server this file measures is the transport, not the policy in front of it. The governance
// defaults shed a peer at PEER_LIMIT_RATE_PER_SECOND with a burst of PEER_LIMIT_BURST, which a
// loopback channel answering tens of thousands of calls a second exceeds on every iteration:
// every call then comes back RESOURCE_EXHAUSTED, the refusal path logs one line per call, and the
// number says nothing about the event loop. The limiter has its own tests; here it is in the way.
RpcServer::Options benchmark_server_options() {
    RpcServer::Options options;
    options.use_peer_limit = false;
    return options;
}

// One loopback server per benchmark process: reactor(s) on their own threads,
// a raw echo service that returns the request payload unchanged.
class EchoServer {
public:
    // reactors == 1 keeps an external reactor (classic layout); reactors > 1
    // uses the RpcServer reactor pool, which accepts on one listener and
    // dispatches round-robin.
    explicit EchoServer(std::size_t reactors = 1) {
        const auto options = benchmark_server_options();
        if (reactors <= 1) {
            reactor_ = std::make_unique<DefaultReactor>();
            if (!reactor_->open().has_value()) {
                return;
            }
            server_ = std::make_unique<RpcServer>(*reactor_, options);
        } else {
            server_ = std::make_unique<RpcServer>(reactors, options);
            if (server_->reactor_count() != reactors) {
                return;
            }
        }
        const auto registered = server_->register_service(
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
        // The same echo written into the caller's buffer, so the two shapes can be measured
        // against each other without the transport in between.
        const auto registered_in_place = server_->register_in_place_service(
            "EchoInPlace",
            [](std::string_view method, tinyrpc::BufferView request,
               Buffer& out) -> Expected<void> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                out.append(request);
                return Expected<void>{};
            });
        if (!registered_in_place.has_value()) {
            return;
        }
        if (!server_->start("127.0.0.1", 0).has_value()) {
            return;
        }
        started_ = true;
        if (reactor_ != nullptr) {
            loop_ = std::thread([this] { (void)reactor_->run(); });
        } else {
            server_->start_background();
        }
    }

    ~EchoServer() {
        if (reactor_ != nullptr) {
            reactor_->stop();
            if (loop_.joinable()) {
                loop_.join();
            }
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    EchoServer(const EchoServer&) = delete;
    EchoServer& operator=(const EchoServer&) = delete;

    bool started() const noexcept { return started_; }

    std::uint16_t port() const noexcept { return server_->port(); }

    // The server side of one reply, without a peer in between.
    Expected<Buffer> call(tinyrpc::BufferView request) {
        return server_->invoke_unary("Echo", "Echo", request);
    }

    // The same call, answering into a buffer the caller keeps across calls.
    Expected<void> call_into(tinyrpc::BufferView request, Buffer& out) {
        return server_->invoke_unary_into("EchoInPlace", "Echo", request, out);
    }

private:
    std::unique_ptr<DefaultReactor> reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
    bool started_ = false;
};

EchoServer& echo_server() {
    static EchoServer server;
    return server;
}

// One server per reactor count; benchmark threads share it.
EchoServer& pooled_echo_server(std::size_t reactors) {
    static std::mutex mutex;
    static std::map<std::size_t, std::unique_ptr<EchoServer>> servers;
    std::lock_guard<std::mutex> lock(mutex);
    auto& server = servers[reactors];
    if (server == nullptr) {
        server = std::make_unique<EchoServer>(reactors);
    }
    return *server;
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

// What the server side of one reply cost, counted at the allocator rather than read off the
// code. The transport is out of the picture on purpose: a channel has to decode a reply into
// storage of its own, and counting that would describe the channel instead of the reply path.
// The call measured is the one a gateway makes when it fans a call out -- one registered
// service, one handler, one reply.
void report_reply_allocations(benchmark::State& state, std::size_t payload_size,
                              std::size_t allocated, std::size_t replies) {
    state.SetLabel(std::to_string(payload_size) + "B payload, server side");
    state.SetBytesProcessed(static_cast<std::int64_t>(replies) *
                            static_cast<std::int64_t>(payload_size) * 2);
    state.counters["payload_bytes"] = static_cast<double>(payload_size);
    // The number the case is about. Counted as a total and divided here rather than per
    // iteration, so the division cannot drift from what the loop actually did.
    state.counters["allocs_per_reply"] =
        replies == 0 ? 0.0 : static_cast<double>(allocated) / static_cast<double>(replies);
}

// The reply is returned by value: every call allocates a buffer to return it in.
void bm_local_echo_allocations_by_value(benchmark::State& state) {
    EchoServer& server = echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const std::size_t payload_size = static_cast<std::size_t>(state.range(0));
    const Buffer payload = make_payload(payload_size);
    {
        const auto warmup = server.call(payload.view());
        if (!warmup.has_value()) {
            state.SkipWithError("warmup call failed");
            return;
        }
    }

    std::size_t allocated = 0;
    std::size_t replies = 0;
    for (auto _ : state) {
        const std::size_t before = bench_count::allocations();
        const auto reply = server.call(payload.view());
        const std::size_t after = bench_count::allocations();
        if (!reply.has_value()) {
            state.SkipWithError("echo call failed");
            break;
        }
        allocated += after - before;
        ++replies;
        benchmark::DoNotOptimize(reply.value().data());
    }
    report_reply_allocations(state, payload_size, allocated, replies);
}

// The sizes stop at 256 bytes on purpose. By 4 KiB both shapes are one memory copy of the reply
// and little else, and how fast a host copies is not a property of the reply path: the same case
// read 195 ns here and 1.5 us on the CI runner, which rounded both shapes onto the same number
// and made the pair look like a 7x and 11x regression against an anchor built from compute-bound
// cases. The counter above is what these cases are about, and it is exact at every size.
BENCHMARK(bm_local_echo_allocations_by_value)->Arg(16)->Arg(64)->Arg(256)->ArgName("payload_bytes");

// The reply is written into a buffer the caller keeps, so a steady stream of replies allocates
// nothing after the first one grew the buffer to size.
void bm_local_echo_allocations_in_place(benchmark::State& state) {
    EchoServer& server = echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const std::size_t payload_size = static_cast<std::size_t>(state.range(0));
    const Buffer payload = make_payload(payload_size);
    Buffer out;
    {
        // The first call is what gives the buffer its capacity; measuring it would report the
        // growth of the buffer instead of the cost of a reply.
        const auto warmup = server.call_into(payload.view(), out);
        if (!warmup.has_value()) {
            state.SkipWithError("warmup call failed");
            return;
        }
    }

    std::size_t allocated = 0;
    std::size_t replies = 0;
    for (auto _ : state) {
        const std::size_t before = bench_count::allocations();
        const auto served = server.call_into(payload.view(), out);
        const std::size_t after = bench_count::allocations();
        if (!served.has_value()) {
            state.SkipWithError("in-place echo call failed");
            break;
        }
        allocated += after - before;
        ++replies;
        benchmark::DoNotOptimize(out.data());
    }
    report_reply_allocations(state, payload_size, allocated, replies);
}

// Same sizes as the by-value case above, for the same reason.
BENCHMARK(bm_local_echo_allocations_in_place)->Arg(16)->Arg(64)->Arg(256)->ArgName("payload_bytes");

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

// Reactor pool scaling: the same 8 client threads hit a server that owns N
// reactors (one listener, round-robin dispatch), so the aggregate QPS shows how
// far the server side scales past a single epoll thread.
void bm_unary_echo_reactor_pool(benchmark::State& state) {
    const std::size_t reactors = static_cast<std::size_t>(state.range(0));
    EchoServer& server = pooled_echo_server(reactors);
    if (!server.started()) {
        state.SkipWithError("failed to start the reactor pool");
        return;
    }
    const Buffer payload = make_payload(BENCHMARK_CONCURRENT_PAYLOAD_SIZE);
    static thread_local std::unique_ptr<RpcChannel> channel;
    if (channel == nullptr || channel->port() != server.port()) {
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
            state.SkipWithError("reactor pool echo call failed");
            break;
        }
        benchmark::DoNotOptimize(reply.value().size());
    }
    state.SetLabel(std::to_string(reactors) + " reactor(s), " + std::to_string(state.threads()) +
                   " clients, qps is the sum over clients");
    report_payload(state, BENCHMARK_CONCURRENT_PAYLOAD_SIZE, started);
}
BENCHMARK(bm_unary_echo_reactor_pool)
    ->Arg(1)
    ->Arg(2)
    ->Arg(4)
    ->Arg(8)
    ->Threads(4)
    ->ArgName("reactors");

bool send_all(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t sent =
            ::send(fd, data + offset, size - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pending{fd, POLLOUT, 0};
            int ready = 0;
            // -pg installs a SIGPROF sampling timer; without SA_RESTART it
            // interrupts poll(), so retry instead of treating EINTR as fatal.
            do {
                ready = ::poll(&pending, 1, 5000);
            } while (ready < 0 && errno == EINTR);
            if (ready <= 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

// Reads and discards `count` response frames. Decoding many frames out of one
// read buffer is exactly the path the server batching optimization targets.
bool read_responses(int fd, std::size_t count) {
    Buffer incoming;
    std::size_t received = 0;
    while (received < count) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            incoming.consume(decoded->encoded.size());
            ++received;
            continue;
        }
        if (decoded.error() != ErrorCode::TRUNCATED) {
            return false;
        }
        const tinyrpc::MutableBufferView room = incoming.writable_chunk(64 * 1024);
        const ssize_t n = ::recv(fd, room.data(), room.size(), 0);
        if (n > 0) {
            incoming.commit(static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{fd, POLLIN, 0};
            int ready = 0;
            do {
                ready = ::poll(&pending, 1, 5000);
            } while (ready < 0 && errno == EINTR);
            if (ready <= 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

// Pipelined unary echo: keep `depth` requests in flight per connection instead
// of one. A synchronous channel is bounded by the loopback round trip (~40k
// QPS); pipelining amortizes the round trip and syscalls over the whole batch,
// which is the only way to reach multi-million aggregate QPS.
void bm_unary_echo_pipelined(benchmark::State& state) {
    const std::size_t depth = static_cast<std::size_t>(state.range(0));
    // range(1) == 0 selects the single external reactor; a positive value
    // selects a reactor pool of that size.
    const std::size_t reactors = static_cast<std::size_t>(state.range(1));
    EchoServer& server = reactors > 0 ? pooled_echo_server(reactors) : echo_server();
    if (!server.started()) {
        state.SkipWithError("failed to start the loopback rpc server");
        return;
    }
    const Buffer payload = make_payload(BENCHMARK_CONCURRENT_PAYLOAD_SIZE);

    static thread_local std::unique_ptr<tinyrpc::FdGuard> connection;
    static thread_local std::uint16_t connection_port = 0;
    if (connection == nullptr || connection_port != server.port()) {
        auto connected =
            tinyrpc::connect_tcp("127.0.0.1", server.port(), BENCHMARK_CALL_TIMEOUT_MS);
        if (!connected.has_value()) {
            state.SkipWithError("failed to connect the pipelined client");
            return;
        }
        connection = std::make_unique<tinyrpc::FdGuard>(std::move(connected.value()));
        connection_port = server.port();
    }
    const int fd = connection->get();

    Buffer batch;
    batch.reserve(depth * (tinyrpc::RPC_FRAME_HEADER_SIZE + payload.size() + 32));
    for (std::size_t index = 0; index < depth; ++index) {
        tinyrpc::codec::FrameHeader header;
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = index + 1;
        const auto encoded =
            tinyrpc::codec::encode_frame(header, tinyrpc::BufferView("Echo"),
                                         tinyrpc::BufferView("Echo"), payload.view(), batch);
        if (!encoded.has_value()) {
            state.SkipWithError("failed to encode the pipelined batch");
            return;
        }
    }

    if (!send_all(fd, batch.data(), batch.size()) || !read_responses(fd, depth)) {
        state.SkipWithError("pipelined warmup failed");
        return;
    }

    std::uint64_t calls = 0;
    const auto started = std::chrono::steady_clock::now();
    for (auto _ : state) {
        if (!send_all(fd, batch.data(), batch.size()) || !read_responses(fd, depth)) {
            state.SkipWithError("pipelined echo failed");
            break;
        }
        calls += depth;
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double qps = seconds > 0.0 ? static_cast<double>(calls) / seconds : 0.0;
    state.SetBytesProcessed(static_cast<std::int64_t>(calls) * 2 *
                            static_cast<std::int64_t>(BENCHMARK_CONCURRENT_PAYLOAD_SIZE));
    state.counters["payload_bytes"] = static_cast<double>(BENCHMARK_CONCURRENT_PAYLOAD_SIZE);
    state.counters["depth"] = static_cast<double>(depth);
    state.counters["qps"] = qps;
    state.SetLabel(std::to_string(depth) + " in flight, " + std::to_string(state.threads()) +
                   " client(s), " + std::to_string(reactors == 0 ? 1 : reactors) +
                   " reactor(s), qps is the sum over clients");
}
BENCHMARK(bm_unary_echo_pipelined)
    ->Args({1, 0})
    ->Args({8, 0})
    ->Args({32, 0})
    ->Args({128, 0})
    ->Args({512, 0})
    ->Args({1024, 0})
    ->Threads(1)
    ->ArgName("depth");

// Aggregate throughput: four pipelined clients spread over a reactor pool.
// This is the shape a 10M-class result has to take.
BENCHMARK(bm_unary_echo_pipelined)
    ->ArgsProduct({{128, 512}, {1, 2, 4, 8}})
    ->Threads(4)
    ->ArgName("depth,reactors");

// Eight pipelined clients: enough client threads to saturate a reactor pool
// without the client itself becoming the bottleneck.
BENCHMARK(bm_unary_echo_pipelined)
    ->ArgsProduct({{512, 1024}, {4, 8}})
    ->Threads(8)
    ->ArgName("depth,reactors");

// Sixteen pipelined clients against the reactor pool: the client threads are
// mostly blocked in poll(), so oversubscribing them against the reactors is
// fine and is what a 10M-class aggregate needs.
BENCHMARK(bm_unary_echo_pipelined)
    ->ArgsProduct({{1024}, {8}})
    ->Threads(16)
    ->ArgName("depth,reactors");

}  // namespace

BENCHMARK_MAIN();
