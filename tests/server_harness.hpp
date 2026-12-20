#ifndef TINYRPC_TESTS_SERVER_HARNESS_HPP
#define TINYRPC_TESTS_SERVER_HARNESS_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

#include "reactor_loop.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"

namespace tinyrpc::test {

// Everything a case needs to have one HTTP/2 endpoint running on its own thread: the reactor, the
// server, the loop that drives it, and optionally the pool its handlers run on.
//
// It exists for the shutdown order, which is not guessable and fails in a way that hides itself: a
// worker still publishing a reply into a stopped loop, or a connection destroyed while the loop can
// still dispatch to it, both look like a random core dump in a case that had already passed its
// assertions. Every piece already stops itself in its own destructor, so the order is expressed the
// only way it cannot drift -- by the order the members are declared, destroyed back to front:
//
//   handler_release_  runs the case's release hook, so a handler parked on a flag the case never
//                     set returns instead of stalling the drain below;
//   pool_             drains and its workers exit, so nothing can post to the loop any more;
//   loop_             stops the reactor and joins the thread, so nothing is dispatching and no
//                     posted task is mid-flight;
//   server_           unregisters its sockets from a reactor that is no longer turning;
//   reactor_          closes last, with nothing left pointing at it.
//
// Construction goes the other way -- the pool is started and the server built in start() -- so the
// declaration order below is exclusively about how this object goes away.
class ServerHarness {
public:
    struct Config {
        // The case's own server options. `handler_pool` is filled in from `workers`.
        ::tinyrpc::http2::Http2Server::Options server{};
        // 0 keeps handlers on the reactor thread: no pool is created and none is configured.
        std::size_t workers = 0;
        // 0 leaves the pool's own floor in place; the queue rounds its capacity up regardless.
        std::size_t queue_capacity = 0;
        // Runs before the loop starts, which is where the routes belong: registering them through
        // server() afterwards would mutate the route table while the loop reads it.
        std::function<void(::tinyrpc::http2::Http2Server&)> configure{};
    };

    ServerHarness() = default;

    ServerHarness(const ServerHarness&) = delete;
    ServerHarness& operator=(const ServerHarness&) = delete;
    ServerHarness(ServerHarness&&) = delete;
    ServerHarness& operator=(ServerHarness&&) = delete;

    // Listens on a port the kernel picks, so cases can share a machine. A failure leaves an object
    // that is still safe to destroy: whatever was built is stopped in the order above.
    Expected<void> start(Config config) {
        const Expected<void> opened = reactor_.open();
        if (!opened) {
            return opened.error();
        }
        if (config.workers != 0) {
            ThreadPool::Options pool_options;
            pool_options.min_workers = config.workers;
            pool_options.max_workers = config.workers;
            if (config.queue_capacity != 0) {
                pool_options.queue_capacity = config.queue_capacity;
            }
            pool_options.idle_timeout_ms = 60000;
            pool_ = std::make_shared<ThreadPool>(pool_options);
            const Expected<void> started = pool_->start();
            if (!started) {
                return started.error();
            }
            config.server.handler_pool = pool_;
        }
        server_ =
            std::make_unique<::tinyrpc::http2::Http2Server>(reactor_, std::move(config.server));
        if (config.configure) {
            config.configure(*server_);
        }
        const Expected<void> listening = server_->start("127.0.0.1", 0);
        if (!listening) {
            return listening.error();
        }
        loop_ = std::make_unique<ReactorLoop>(
            reactor_, [this] { reactor_thread_ = std::this_thread::get_id(); });
        return make_ok();
    }

    // The place to let go of a handler the case parked on a flag. Registered once and run on the
    // way out, so a case that fails before it would have set that flag still tears down.
    void release_blocked_handlers(std::function<void()> hook) {
        handler_release_.on_shutdown(std::move(hook));
    }

    ::tinyrpc::http2::Http2Server& server() { return *server_; }

    ThreadPool& pool() { return *pool_; }

    DefaultReactor& reactor() { return reactor_; }

    std::uint16_t port() const { return server_->port(); }

    // Identifies the loop thread, so a handler can say where it ran.
    std::thread::id reactor_thread() const { return reactor_thread_; }

private:
    // A hook that fires from its own destructor, which is what puts it before the pool drains.
    class HandlerRelease {
    public:
        HandlerRelease() = default;
        HandlerRelease(const HandlerRelease&) = delete;
        HandlerRelease& operator=(const HandlerRelease&) = delete;
        ~HandlerRelease() {
            if (hook_) {
                hook_();
            }
        }

        void on_shutdown(std::function<void()> hook) { hook_ = std::move(hook); }

    private:
        std::function<void()> hook_{};
    };

    DefaultReactor reactor_;
    std::unique_ptr<::tinyrpc::http2::Http2Server> server_;
    std::unique_ptr<ReactorLoop> loop_;
    std::shared_ptr<ThreadPool> pool_;
    HandlerRelease handler_release_;
    std::thread::id reactor_thread_{};
};

// The one route these cases need: answer with the request message. Called from
// Config::configure, where the route table still belongs to the caller alone -- the loop has not
// started, so nothing is reading it yet.
inline void route_echo(::tinyrpc::http2::Http2Server& server) {
    server.route("/echo/Echo", [](const ::tinyrpc::http2::GrpcRequest& request) {
        ::tinyrpc::http2::GrpcReply reply;
        reply.message = request.message;
        return reply;
    });
}

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_SERVER_HARNESS_HPP
