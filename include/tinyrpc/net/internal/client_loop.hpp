#ifndef TINYRPC_NET_INTERNAL_CLIENT_LOOP_HPP
#define TINYRPC_NET_INTERNAL_CLIENT_LOOP_HPP

// The thread an outbound client owner keeps for its own connections.
//
// A client has no accept loop to hang its sockets on, so blocking code either waits inside the
// caller or invents a thread per connection. This class is the third shape: one reactor, one
// thread, started on the owner's first call and used by every connection that owner opens --
// asynchronous dialing, name resolution on workers, TLS handshakes and the reads and writes that
// follow all arrive as events on that thread, and the caller's own threads only hand work over.
//
// The contract, stated instead of implied:
//
//  * start() is the only call that touches the loop's thread from outside before it exists: it
//    returns once the driver has been built on the loop's thread, so every later post finds it.
//    It is idempotent. The driver belongs to the loop because AsyncLookup starts workers that
//    must be destroyed on the thread that created them.
//  * post() hands a task over and returns: it answers false when the loop is not running, which
//    is a task that will never run rather than an error to wait on. Tasks run in the order they
//    were posted.
//  * run_on_loop() is the blocking twin, for teardown: it returns once the task ran, and runs it
//    inline when the caller already is the loop, so a callback may call it without deadlocking.
//  * stop() joins the thread and must therefore not be called from the loop itself. It destroys
//    the driver on the loop's thread before the reactor stops, so the workers AsyncLookup owns
//    are joined where they were created; connections must be released (through run_on_loop)
//    before it is called, because the driver they were built on dies first.
//  * The tick is the owner's clock: it runs on the loop's thread every interval_ms, and it is
//    where a connection's connect deadline is noticed. It is set before start() so the timer
//    never reads a half published callback.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/client_connection.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/resolver.hpp"

namespace tinyrpc::net::internal {

class ClientLoop {
public:
    using Tick = std::function<void(std::uint64_t now_ms)>;

    explicit ClientLoop(Resolver& answers, AsyncLookup::LookupFn lookup = nullptr,
                        std::uint32_t interval_ms = CLIENT_LOOP_TICK_MS)
        : resolver_(&answers),
          lookup_(std::move(lookup)),
          interval_ms_(interval_ms),
          driver_holder_(reactor_) {}

    ~ClientLoop() { stop(); }

    ClientLoop(const ClientLoop&) = delete;
    ClientLoop& operator=(const ClientLoop&) = delete;

    // Called before start(): the timer that runs the tick is armed with it.
    void set_tick(Tick tick) { tick_ = std::move(tick); }

    // Brings the loop up on first use and answers once its driver exists. Idempotent after the
    // first success; a failed attempt leaves nothing running and may be retried.
    Expected<void> start() {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (thread_.joinable()) {
            return make_ok();
        }
        std::promise<Expected<void>> ready;
        std::future<Expected<void>> answered = ready.get_future();
        thread_ = std::thread([this, ready = std::move(ready)]() mutable {
            thread_id_ = std::this_thread::get_id();
            Expected<void> opened = reactor_.open();
            if (!opened) {
                ready.set_value(opened);
                return;
            }
            // The driver first: the timer is armed through it, and the workers that come with
            // it are created on this thread because this is where they have to be joined.
            driver_ = std::make_unique<ClientDriver>(driver_holder_.get(), *resolver_, lookup_);
            timer_ = std::make_unique<PeriodicTimer>(driver_holder_.get(), interval_ms_,
                                                     [this]() { run_tick(); });
            if (!timer_->valid()) {
                timer_.reset();
                driver_.reset();
                ready.set_value(Expected<void>(ErrorCode::IO_ERROR));
                return;
            }
            running_.store(true, std::memory_order_release);
            ready.set_value(make_ok());
            (void)reactor_.run();
            running_.store(false, std::memory_order_release);
        });
        Expected<void> opened = answered.get();
        if (!opened) {
            if (thread_.joinable()) {
                thread_.join();
            }
            thread_id_ = std::thread::id{};
        }
        return opened;
    }

    // Tears the loop down. Not called from the loop's own thread: it joins it. Connections built
    // on this loop must already be released.
    void stop() noexcept {
        std::lock_guard<std::mutex> lock(start_mutex_);
        if (!thread_.joinable()) {
            return;
        }
        if (running_.load(std::memory_order_acquire)) {
            // Destroyed on the thread that made them, before it stops: the workers behind the
            // driver are joined where they were created, and the timer is disarmed by a driver
            // that is still running.
            std::promise<void> released;
            std::future<void> done = released.get_future();
            std::function<void()> teardown = [this, &released]() {
                if (timer_ != nullptr) {
                    timer_.reset();
                }
                if (driver_ != nullptr) {
                    driver_.reset();
                }
                released.set_value();
            };
            reactor_.post(std::move(teardown));
            done.wait();
            reactor_.stop();
        }
        thread_.join();
        thread_id_ = std::thread::id{};
    }

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    bool in_loop() const noexcept { return std::this_thread::get_id() == thread_id_; }

    bool post(std::function<void()> task) {
        if (!running_.load(std::memory_order_acquire)) {
            return false;
        }
        reactor_.post(std::move(task));
        return true;
    }

    bool run_on_loop(std::function<void()> task) {
        if (in_loop()) {
            task();
            return true;
        }
        if (!running_.load(std::memory_order_acquire)) {
            return false;
        }
        std::promise<void> reached;
        std::future<void> done = reached.get_future();
        std::function<void()> wrapper = [task = std::move(task), &reached]() mutable {
            task();
            reached.set_value();
        };
        reactor_.post(std::move(wrapper));
        done.wait();
        return true;
    }

    // Valid on the loop's thread only, after start().
    ClientDriver& driver() noexcept { return *driver_; }

    Resolver& resolver() noexcept { return *resolver_; }

    static std::uint64_t now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

private:
    void run_tick() {
        if (!tick_) {
            return;
        }
        tick_(now_ms());
    }

    Resolver* resolver_;
    AsyncLookup::LookupFn lookup_;
    std::uint32_t interval_ms_;
    // Declared in this order: the reactor exists before the holder that reads it, and the
    // holder outlives every driver built on it.
    DefaultReactor reactor_;
    IoDriverHolder driver_holder_;

    std::mutex start_mutex_;
    std::thread thread_;
    std::thread::id thread_id_;
    std::unique_ptr<ClientDriver> driver_;
    std::unique_ptr<PeriodicTimer> timer_;
    Tick tick_;
    std::atomic<bool> running_{false};
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_INTERNAL_CLIENT_LOOP_HPP
