#ifndef TINYRPC_CONCURRENCY_THREAD_POOL_HPP
#define TINYRPC_CONCURRENCY_THREAD_POOL_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/util/internal/mpsc_queue.hpp"

namespace tinyrpc {

// Business thread pool: a fixed floor of workers, soft growth under backlog,
// idle reclamation back to the floor, and a bounded lock-free task queue.
//
// submit() fails fast with RESOURCE_EXHAUSTED when the queue is full instead of
// blocking IO threads, and stop() drains every accepted task before returning.
//
// A stop() that runs on one of the pool's own workers is the one case it cannot
// drain: the caller is one of the threads it would wait for. It closes admission
// and returns, says in the log that the drain is still running instead of
// reporting a stop it did not observe, and the workers it could not wait for
// finish what is left in the queue.
//
// Admission and shutdown are decided under one lock: a submit() either enqueues
// its task and counts it before the closing path shuts admission, or it sees the
// closed pool and refuses. There is no window in which a task is counted but no
// worker will ever look at it, and none in which the count is decremented before
// it was incremented.
//
// Every worker holds the pool's state through a shared_ptr, not through `this`.
// A worker that is still inside a task when a bounded stop gives up therefore
// keeps exactly the state it is reading alive, and the pool object can be
// destroyed on schedule: what survives a timeout is one thread running caller
// code, not an entire pool pinned into a process-lifetime container.
class ThreadPool {
public:
    struct Options {
        std::size_t min_workers = THREAD_POOL_MIN_WORKER_COUNT;
        std::size_t max_workers = THREAD_POOL_MAX_WORKER_COUNT;
        std::size_t queue_capacity = THREAD_POOL_MAX_PENDING_TASK_COUNT;
        std::uint32_t idle_timeout_ms = THREAD_POOL_IDLE_TIMEOUT_MS;
    };

private:
    // Everything a worker touches. Held by the pool and by every running worker,
    // so the state outlives whichever of them finishes first.
    struct Core {
        explicit Core(Options options) : options_(options), queue_(options.queue_capacity) {}

        Options options_;
        ::tinyrpc::util::internal::MpscQueue<std::function<void()>> queue_;
        std::atomic<bool> running_{false};
        bool accepting_ = false;  // guarded by mutex_
        // Set when a bounded stop gave up on a worker. Irreversible: the pool this
        // belongs to is being destroyed, and a straggler that saw a reusable state
        // would re-enter the loop on a queue nobody will ever drain again.
        bool abandoned_ = false;   // guarded by mutex_
        std::size_t workers_ = 0;  // guarded by mutex_
        std::atomic<std::size_t> pending_{0};
        std::atomic<std::uint64_t> completed_{0};
        std::atomic<std::uint64_t> rejected_{0};
        std::atomic<std::uint64_t> failed_{0};
        mutable std::mutex mutex_;
        std::condition_variable cv_;
        std::condition_variable idle_cv_;
    };

public:
    ThreadPool() : ThreadPool(Options{}) {}

    explicit ThreadPool(Options options) : core_(std::make_shared<Core>(normalize(options))) {}

    ~ThreadPool() {
        bool abandoned = false;
        {
            std::lock_guard<std::mutex> lock(core_->mutex_);
            abandoned = core_->abandoned_;
        }
        // A pool that gave up on a worker has nothing left to wait for: that worker owns
        // the state now and releases it when the caller's code returns.
        if (!abandoned) {
            stop();
        }
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    Expected<void> start() {
        std::lock_guard<std::mutex> lock(core_->mutex_);
        if (core_->abandoned_) {
            return ErrorCode::THREAD_POOL_NOT_RUNNING;
        }
        if (core_->accepting_) {
            return make_ok();
        }
        // A stop that is still draining leaves its workers counted in `workers_`. Spawning
        // now would put two owners on the same counter for the rest of the pool's life, so
        // the pool refuses instead of guessing which one is right.
        if (core_->workers_ != 0) {
            return ErrorCode::THREAD_POOL_NOT_RUNNING;
        }
        core_->accepting_ = true;
        core_->running_.store(true, std::memory_order_release);
        for (std::size_t index = 0; index < core_->options_.min_workers; ++index) {
            spawn_locked(core_);
        }
        if (core_->workers_ == 0) {
            // The floor could not be started at all: report the failure the way every other
            // refusal is reported instead of leaving a pool that accepts tasks nobody runs.
            core_->accepting_ = false;
            core_->running_.store(false, std::memory_order_release);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        TINYRPC_LOG_INFO("thread pool started: workers=%zu max_workers=%zu queue_capacity=%zu",
                         core_->workers_, core_->options_.max_workers,
                         core_->options_.queue_capacity);
        return make_ok();
    }

    // Rejects new tasks, drains the queue, and waits for every worker to exit.
    //
    // Called from inside one of this pool's own tasks, it cannot wait for what it just
    // closed: the caller is one of the workers it would be waiting for. It closes
    // admission and returns at once. Nothing is left dangling by that -- the state belongs
    // to the workers, not to this object -- but the drain is unfinished when this returns,
    // and the thread that would have observed it is the one still inside caller code.
    void stop() {
        std::shared_ptr<Core> core = core_;
        const bool on_own_worker = current_worker() == core.get();
        {
            std::lock_guard<std::mutex> lock(core->mutex_);
            if (core->abandoned_) {
                return;
            }
            close_locked(*core);
        }
        if (on_own_worker) {
            TINYRPC_LOG_WARN(
                "thread pool stopped from one of its own workers: admission is closed, the "
                "queue drains on the other workers, and this thread cannot join itself");
            return;
        }
        std::unique_lock<std::mutex> lock(core->mutex_);
        core->idle_cv_.wait(lock, [&] { return core->workers_ == 0; });
        log_stopped(*core);
    }

    // The same contract as stop(), except that the wait for the workers is bounded. It
    // returns true when every worker came back. False means some worker is still inside a
    // task after `timeout`: the pool then abandons its state to that worker, so the pool
    // object may be destroyed without waiting for code it does not control. Admission stays
    // closed for good, and start() refuses from here on, because the thread that is still
    // running belongs to a pool that no longer exists.
    [[nodiscard]] bool stop_for(std::chrono::milliseconds timeout) {
        std::shared_ptr<Core> core = core_;
        {
            std::lock_guard<std::mutex> lock(core->mutex_);
            if (core->abandoned_) {
                return false;
            }
            close_locked(*core);
        }
        std::unique_lock<std::mutex> lock(core->mutex_);
        if (!core->idle_cv_.wait_for(lock, timeout, [&] { return core->workers_ == 0; })) {
            const std::size_t stranded = core->workers_;
            core->abandoned_ = true;
            lock.unlock();
            TINYRPC_LOG_WARN(
                "thread pool abandoned: %zu worker(s) still running caller code %lld ms after "
                "stop; their threads own the pool state and release it when that code returns",
                stranded, static_cast<long long>(timeout.count()));
            return false;
        }
        log_stopped(*core);
        return true;
    }

    bool running() const noexcept { return core_->running_.load(std::memory_order_acquire); }

    // Queues one task. Returns THREAD_POOL_NOT_RUNNING before start()/after
    // stop(), RESOURCE_EXHAUSTED when the bounded queue is full.
    Expected<void> submit(std::function<void()> task) {
        if (!task) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::shared_ptr<Core> core = core_;
        bool rejected = false;
        std::size_t workers_snapshot = 0;
        {
            std::lock_guard<std::mutex> lock(core->mutex_);
            if (!core->accepting_) {
                return ErrorCode::THREAD_POOL_NOT_RUNNING;
            }
            // Grow first, push second: a spawn that fails leaves the queue and the count as they
            // were, so the refusal the caller reads -- a full queue -- describes the state it
            // actually left behind.
            grow_locked(core);
            if (core->queue_.try_push(std::move(task))) {
                // Counted under the same lock a worker takes before it pops, so the decrement
                // can never outrun the increment.
                core->pending_.fetch_add(1, std::memory_order_relaxed);
                core->cv_.notify_one();
            } else {
                rejected = true;
                workers_snapshot = core->workers_;
            }
        }
        if (rejected) {
            core->rejected_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_DEBUG("task rejected: pending=%zu workers=%zu",
                              core->pending_.load(std::memory_order_relaxed), workers_snapshot);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        return make_ok();
    }

    std::size_t worker_count() const {
        std::lock_guard<std::mutex> lock(core_->mutex_);
        return core_->workers_;
    }

    std::size_t pending_count() const noexcept {
        return core_->pending_.load(std::memory_order_relaxed);
    }

    std::uint64_t completed_count() const noexcept {
        return core_->completed_.load(std::memory_order_relaxed);
    }

    std::uint64_t rejected_count() const noexcept {
        return core_->rejected_.load(std::memory_order_relaxed);
    }

    std::uint64_t failed_count() const noexcept {
        return core_->failed_.load(std::memory_order_relaxed);
    }

    const Options& options() const noexcept { return core_->options_; }

private:
    // Closes admission and wakes every worker. Admission stays closed until the next
    // start(): a worker decides to leave on `!accepting_`, so reopening it at the end of a
    // stop would let a submit that raced the stop be accepted into a pool that has no
    // worker left to run it. Must be called with the core's lock held.
    static void close_locked(Core& core) {
        core.accepting_ = false;
        core.running_.store(false, std::memory_order_release);
        core.cv_.notify_all();
    }

    // Which pool's loop this thread is running, so stop() can tell "called from inside one
    // of the pool's own tasks" from "called by the owner". Only worker_loop writes it, and
    // it puts back what it found: a pool created inside a task must not inherit the identity
    // of the worker that created it.
    static const Core*& current_worker() noexcept {
        static thread_local const Core* core = nullptr;
        return core;
    }

    static void log_stopped(const Core& core) {
        TINYRPC_LOG_INFO(
            "thread pool stopped: completed=%llu rejected=%llu failed=%llu",
            static_cast<unsigned long long>(core.completed_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(core.rejected_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(core.failed_.load(std::memory_order_relaxed)));
    }

    static Options normalize(Options options) {
        if (options.min_workers == 0) {
            options.min_workers = 1;
        }
        if (options.max_workers < options.min_workers) {
            options.max_workers = options.min_workers;
        }
        if (options.queue_capacity == 0) {
            options.queue_capacity = 1;
        }
        if (options.idle_timeout_ms == 0) {
            options.idle_timeout_ms = 1;
        }
        return options;
    }

    // Must be called with the core's lock held. The worker takes the core, never `this`, so
    // the state it reads stays alive even if the pool object does not.
    //
    // Thread creation is the one failure std::thread reports as an exception rather than a
    // value. It is caught here because the caller of submit() asked for a queue slot and has
    // no way to tell a system_error apart from a task that was in fact queued: the pool either
    // grows or it does not, and `workers_` only counts threads that exist.
    static bool spawn_locked(const std::shared_ptr<Core>& core) {
        try {
            std::thread(&ThreadPool::worker_loop, core).detach();
        } catch (...) {
            return false;
        }
        ++core->workers_;
        return true;
    }

    // Grows the pool when the backlog is at least twice the worker count.
    // Must be called with the core's lock held.
    static void grow_locked(const std::shared_ptr<Core>& core) {
        if (!core->accepting_) {
            return;
        }
        if (core->workers_ >= core->options_.max_workers) {
            return;
        }
        if (core->pending_.load(std::memory_order_relaxed) <= core->workers_ * 2) {
            return;
        }
        if (!spawn_locked(core)) {
            TINYRPC_LOG_WARN("thread pool could not grow past %zu worker(s)", core->workers_);
            return;
        }
        TINYRPC_LOG_DEBUG("thread pool grew to %zu workers (pending=%zu)", core->workers_,
                          core->pending_.load(std::memory_order_relaxed));
    }

    static void worker_loop(std::shared_ptr<Core> core) {
        const Core*& current = current_worker();
        const Core* const previous = current;
        current = core.get();
        std::unique_lock<std::mutex> lock(core->mutex_);
        for (;;) {
            std::function<void()> task;
            if (core->queue_.try_pop(task)) {
                core->pending_.fetch_sub(1, std::memory_order_relaxed);
                lock.unlock();
                try {
                    task();
                } catch (...) {
                    core->failed_.fetch_add(1, std::memory_order_relaxed);
                }
                core->completed_.fetch_add(1, std::memory_order_relaxed);
                lock.lock();
                continue;
            }

            if (!core->accepting_ && core->pending_.load(std::memory_order_relaxed) == 0) {
                break;
            }

            const bool woken = core->cv_.wait_for(
                lock, std::chrono::milliseconds(core->options_.idle_timeout_ms), [&] {
                    return !core->accepting_ || core->pending_.load(std::memory_order_relaxed) != 0;
                });
            if (!woken && core->workers_ > core->options_.min_workers &&
                core->pending_.load(std::memory_order_relaxed) == 0) {
                TINYRPC_LOG_DEBUG("thread pool reclaimed an idle worker, %zu remain",
                                  core->workers_ - 1);
                break;
            }
        }
        --core->workers_;
        core->idle_cv_.notify_all();
        current = previous;
    }

    std::shared_ptr<Core> core_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_CONCURRENCY_THREAD_POOL_HPP
