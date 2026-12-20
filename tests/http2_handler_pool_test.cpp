// The handler boundary: where a call runs, and what happens to its answer afterwards. With no
// pool configured a handler stays on the reactor thread, exactly as before; with one, a handler
// that blocks costs a worker instead of every connection on that reactor, the reply travels back
// to the reactor to be written, and a reply that comes back after the stream or the whole
// connection is gone is dropped instead of written about a call that no longer exists.
#include "test_socket_compat.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <atomic>
#include <chrono>  // IWYU pragma: keep
#include <condition_variable>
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

#include "server_harness.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::ThreadPool;
using tinyrpc::http2::CallResult;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::test::ServerHarness;

namespace h2 = ::tinyrpc::http2::internal;

// Waits for a condition the server publishes from another thread. Every assertion here is about
// something a worker or the reactor does after the call that asked for it, so a fixed sleep would
// be either flaky or slow.
template <typename Predicate>
bool eventually(Predicate predicate, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

// A rendezvous two handlers can both reach: the first waits for the second, so a call that runs
// where it cannot overlap times out and the case fails on its own terms rather than hanging.
class Rendezvous {
public:
    explicit Rendezvous(int expected) : expected_(expected) {}

    void arrive_and_wait(std::chrono::milliseconds patience) {
        std::unique_lock<std::mutex> lock(mutex_);
        ++arrived_;
        cv_.notify_all();
        cv_.wait_for(lock, patience, [this] { return arrived_ >= expected_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int expected_;
    int arrived_ = 0;
};

class Http2HandlerPoolTest : public ::testing::Test {
protected:
    // `workers` and `queue_capacity` are what make a pool either able to overlap two calls or not
    // able to hold a third, and `configure` registers the routes before the loop starts.
    void start_server(std::size_t workers, std::size_t queue_capacity,
                      std::function<void(Http2Server&)> configure, bool with_pool = true) {
        ServerHarness::Config config;
        config.workers = with_pool ? workers : 0;
        config.queue_capacity = queue_capacity;
        config.server.idle_timeout_ms = 0;
        config.configure = std::move(configure);
        ASSERT_TRUE(harness_.start(std::move(config)).has_value());
        // A case that parks a worker on this and then fails still shuts down: the hook runs before
        // the pool is drained, whether or not the case got as far as setting the flag itself.
        harness_.release_blocked_handlers([this] { release_.store(true); });
    }

    // A client of its own per call: Client::unary() blocks until the answer is in, so overlapping
    // two calls means two connections, which is also how the pool is meant to help -- one slow
    // call must not hold up another connection.
    std::unique_ptr<Client> make_client() {
        auto client = std::make_unique<Client>();
        EXPECT_TRUE(client->connect("127.0.0.1", harness_.port()).has_value());
        return client;
    }

    Http2Server& server() { return harness_.server(); }

    // The harness owns the reactor, the loop, the server and the pool, and destroys them in the
    // one order that is safe; a fixture that wrote that order itself would be one mistake away
    // from the core dump this exists to prevent.
    ServerHarness harness_;
    std::atomic<bool> release_{false};
};

TEST_F(Http2HandlerPoolTest, RunsTwoCallsAtOnceThatEachWaitForTheOther) {
    Rendezvous both(2);
    start_server(2, 8, [&both](Http2Server& server) {
        server.route("/echo/Echo", [&both](const GrpcRequest& request) {
            both.arrive_and_wait(std::chrono::milliseconds(800));
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });

    auto first = make_client();
    auto second = make_client();
    CallResult first_result;
    CallResult second_result;
    std::thread one([&] {
        const auto result = first->unary("/echo/Echo", BufferView(std::string_view("one")));
        ASSERT_TRUE(result.has_value());
        first_result = result.value();
    });
    std::thread two([&] {
        const auto result = second->unary("/echo/Echo", BufferView(std::string_view("two")));
        ASSERT_TRUE(result.has_value());
        second_result = result.value();
    });
    one.join();
    two.join();

    // Inline on the reactor this pair cannot both be inside the handler: the first waits out its
    // patience and answers late, the second starts afterwards. Two workers is what makes the
    // rendezvous and both answers meet.
    EXPECT_EQ(first_result.status, GrpcStatus::Ok);
    EXPECT_EQ(second_result.status, GrpcStatus::Ok);
    EXPECT_EQ(first_result.message, "one");
    EXPECT_EQ(second_result.message, "two");
    EXPECT_EQ(server().offloaded_call_count(), 2U);
    EXPECT_EQ(server().dropped_reply_count(), 0U);
}

TEST_F(Http2HandlerPoolTest, AnswersFromAWorkerOnTheReactorThread) {
    std::atomic<bool> on_reactor{true};
    // Read when the handler runs, not when the route is registered, which is why the id can come
    // from the harness even though the route goes in before the loop exists.
    start_server(1, 4, [this, &on_reactor](Http2Server& server) {
        server.route("/echo/Echo", [this, &on_reactor](const GrpcRequest& request) {
            on_reactor.store(std::this_thread::get_id() == harness_.reactor_thread());
            GrpcReply reply;
            reply.message = request.message;
            reply.metadata.emplace_back("x-handler", "pool");
            return reply;
        });
    });

    auto client = make_client();
    const auto result = client->unary("/echo/Echo", BufferView(std::string_view("payload")));
    ASSERT_TRUE(result.has_value());
    // The handler is off the reactor, and the answer is still exactly the bytes the inline path
    // would have produced: the write itself never left the reactor thread.
    EXPECT_FALSE(on_reactor.load());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    EXPECT_EQ(result.value().message, "payload");
    EXPECT_EQ(server().offloaded_call_count(), 1U);
}

TEST_F(Http2HandlerPoolTest, DropsALateReplyForAStreamThePeerReset) {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    start_server(1, 4, [&entered, &release](Http2Server& server) {
        server.route("/echo/Echo", [&entered, &release](const GrpcRequest& request) {
            entered.store(true);
            // Spins rather than sleeps so the reset arrives while the handler is still inside: the
            // whole point is a reply that has nowhere to go by the time it is ready.
            for (int spin = 0; spin < 3000 && !release.load(); ++spin) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
        // Registered here rather than after the reset below: the loop is reading the table by then,
        // and a route added mid-case would be a data race, not just a late registration.
        server.route("/echo/Other", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = request.message;
            return reply;
        });
    });

    auto socket = tinyrpc::connect_tcp("127.0.0.1", server().port(), 1000);
    ASSERT_TRUE(socket.has_value());
    ASSERT_TRUE(eventually([this] { return server().connection_count() == 1; }));

    h2::HpackEncoder encoder;
    const auto fields = std::vector<std::pair<std::string, std::string>>{
        {":method", "POST"},
        {":scheme", "http"},
        {":path", "/echo/Echo"},
        {":authority", "127.0.0.1"},
        {"content-type", std::string(tinyrpc::http2::GRPC_CONTENT_TYPE)},
        {"te", "trailers"},
    };
    std::string frames = h2::make_settings_frame({}, 0);
    h2::append_frame(frames, h2::FrameType::Headers, h2::FLAG_END_HEADERS, 1,
                     encoder.encode(fields));
    h2::append_frame(frames, h2::FrameType::Data, h2::FLAG_END_STREAM, 1,
                     ::tinyrpc::http2::encode_grpc_message(BufferView(std::string_view("late"))));
    h2::append_frame(frames, h2::FrameType::RstStream, 0, 1,
                     h2::make_rst_stream(1, h2::FrameError::Cancel));

    const std::string preface = std::string(h2::CLIENT_PREFACE) + frames;
    ASSERT_GT(tinyrpc::test::send_bytes(socket->get(), preface.data(), preface.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              0);
    // The reset is sent straight behind the request, so it is read while the handler still runs.
    ASSERT_TRUE(eventually([&entered] { return entered.load(); }));
    release.store(true);

    EXPECT_TRUE(eventually([this] { return server().dropped_reply_count() == 1; }));
    // The connection survives the dropped reply: nothing was written about a call that is gone.
    EXPECT_EQ(server().connection_count(), 1U);

    // ...and it still serves: a fresh client gets its answer from the same endpoint.
    auto client = make_client();
    const auto result = client->unary("/echo/Other", BufferView(std::string_view("after")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().message, "after");
}

TEST_F(Http2HandlerPoolTest, ShedsCallsThePoolWillNotTake) {
    // A full pool is a refusal, not a fallback: running the handler on the reactor because the
    // workers are all busy would put exactly the blocking work back on the loop the pool exists
    // to keep free, and it would do it silently under the load that caused the backlog.
    start_server(1, 4, [](Http2Server& server) { ::tinyrpc::test::route_echo(server); });
    ThreadPool& pool = harness_.pool();
    std::atomic<bool> worker_busy{false};
    ASSERT_TRUE(pool.submit([this, &worker_busy] {
                        worker_busy.store(true);
                        while (!release_.load()) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    })
                    .has_value());
    ASSERT_TRUE(eventually([&worker_busy] { return worker_busy.load(); }));
    // Every slot the queue has, so the call below has nowhere to go. The loop rather than a count:
    // the queue rounds its capacity up to its own floor.
    std::size_t queued = 0;
    while (pool.submit([] {}).has_value()) {
        ++queued;
    }
    ASSERT_GT(queued, 0U);

    auto client = make_client();
    const auto shed = client->unary("/echo/Echo", BufferView(std::string_view("third")));
    ASSERT_TRUE(shed.has_value());
    EXPECT_EQ(shed.value().status, GrpcStatus::ResourceExhausted);
    EXPECT_EQ(shed.value().status_message, "the endpoint is shedding calls");
    EXPECT_EQ(server().shed_call_count(), 1U);
    EXPECT_EQ(server().offloaded_call_count(), 0U);

    release_.store(true);
}

TEST_F(Http2HandlerPoolTest, KeepsTheInlinePathWhenNoPoolIsConfigured) {
    std::atomic<bool> on_reactor{false};
    start_server(
        1, 1,
        [this, &on_reactor](Http2Server& server) {
            server.route("/echo/Echo", [this, &on_reactor](const GrpcRequest& request) {
                on_reactor.store(std::this_thread::get_id() == harness_.reactor_thread());
                GrpcReply reply;
                reply.message = request.message;
                return reply;
            });
        },
        /*with_pool=*/false);

    auto client = make_client();
    const auto result = client->unary("/echo/Echo", BufferView(std::string_view("inline")));
    ASSERT_TRUE(result.has_value());
    // The default is still the reactor thread: no pool means no offload, not a hidden one.
    EXPECT_TRUE(on_reactor.load());
    EXPECT_EQ(result.value().message, "inline");
    EXPECT_EQ(server().offloaded_call_count(), 0U);
}

}  // namespace
