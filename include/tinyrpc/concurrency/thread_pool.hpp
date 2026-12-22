#ifndef TINYRPC_CONCURRENCY_THREAD_POOL_HPP
#define TINYRPC_CONCURRENCY_THREAD_POOL_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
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
class ThreadPool {
public:
    struct Options {
        std::size_t min_workers = THREAD_POOL_MIN_WORKER_COUNT;
        std::size_t max_workers = THREAD_POOL_MAX_WORKER_COUNT;
        std::size_t queue_capacity = THREAD_POOL_MAX_PENDING_TASK_COUNT;
        std::uint32_t idle_timeout_ms = THREAD_POOL_IDLE_TIMEOUT_MS;
    };

    ThreadPool() : ThreadPool(Options{}) {}

    explicit ThreadPool(Options options)
        : options_(normalize(options)), queue_(options_.queue_capacity) {}

    ~ThreadPool() { stop(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    Expected<void> start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_.load(std::memory_order_acquire)) {
            return make_ok();
        }
        stopping_ = false;
        running_.store(true, std::memory_order_release);
        for (std::size_t index = 0; index < options_.min_workers; ++index) {
            spawn_locked();
        }
        TINYRPC_LOG_INFO("thread pool started: workers=%zu max_workers=%zu queue_capacity=%zu",
                         workers_, options_.max_workers, options_.queue_capacity);
        return make_ok();
    }

    // Rejects new tasks, drains the queue, and waits for every worker to exit.
    void stop() {
        if (!begin_stop()) {
            return;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        idle_cv_.wait(lock, [this] { return workers_ == 0; });
        stopping_ = false;
        log_stopped();
    }

    // The same contract as stop(), except that the wait for the workers is bounded: it
    // returns true when every worker came back, and false when some are still inside a
    // task after `timeout`. A pool that reports false must not be destroyed -- the threads
    // are detached and still hold `this` -- and it must not be used for new work either,
    // because `running_` is already false. The caller's remaining option is to keep it
    // alive, which is what a shutdown does for the pool it could not join.
    [[nodiscard]] bool stop_for(std::chrono::milliseconds timeout) {
        if (!begin_stop()) {
            return true;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        if (!idle_cv_.wait_for(lock, timeout, [this] { return workers_ == 0; })) {
            TINYRPC_LOG_WARN("thread pool still holds %zu worker(s) %lld ms after stop", workers_,
                             static_cast<long long>(timeout.count()));
            return false;
        }
        stopping_ = false;
        log_stopped();
        return true;
    }

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    // Queues one task. Returns THREAD_POOL_NOT_RUNNING before start()/after
    // stop(), RESOURCE_EXHAUSTED when the bounded queue is full.
    Expected<void> submit(std::function<void()> task) {
        if (!task) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (!running_.load(std::memory_order_acquire)) {
            return ErrorCode::THREAD_POOL_NOT_RUNNING;
        }

        if (!queue_.try_push(std::move(task))) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                grow_locked();
                cv_.notify_one();
            }
            if (!queue_.try_push(std::move(task))) {  // NOLINT(bugprone-use-after-move)
                rejected_.fetch_add(1, std::memory_order_relaxed);
                TINYRPC_LOG_DEBUG("task rejected: pending=%zu workers=%zu",
                                  pending_.load(std::memory_order_relaxed), workers_);
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
        }

        pending_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            grow_locked();
            cv_.notify_one();
        }
        return make_ok();
    }

    std::size_t worker_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return workers_;
    }

    std::size_t pending_count() const noexcept { return pending_.load(std::memory_order_relaxed); }

    std::uint64_t completed_count() const noexcept {
        return completed_.load(std::memory_order_relaxed);
    }

    std::uint64_t rejected_count() const noexcept {
        return rejected_.load(std::memory_order_relaxed);
    }

    std::uint64_t failed_count() const noexcept { return failed_.load(std::memory_order_relaxed); }

    const Options& options() const noexcept { return options_; }

private:
    // Tells the workers to leave once the queue is empty. Returns false when the pool was
    // already stopped, which is what makes stop() and stop_for() idempotent pairs.
    bool begin_stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            cv_.notify_all();
        }
        return true;
    }

    void log_stopped() const {
        TINYRPC_LOG_INFO(
            "thread pool stopped: completed=%llu rejected=%llu failed=%llu",
            static_cast<unsigned long long>(completed_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(rejected_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(failed_.load(std::memory_order_relaxed)));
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

    // Must be called with mutex_ held.
    void spawn_locked() {
        std::thread(&ThreadPool::worker_loop, this).detach();
        ++workers_;
    }

    // Grows the pool when the backlog is at least twice the worker count.
    // Must be called with mutex_ held.
    void grow_locked() {
        if (!running_.load(std::memory_order_acquire) || stopping_) {
            return;
        }
        if (workers_ >= options_.max_workers) {
            return;
        }
        if (pending_.load(std::memory_order_relaxed) <= workers_ * 2) {
            return;
        }
        spawn_locked();
        TINYRPC_LOG_DEBUG("thread pool grew to %zu workers (pending=%zu)", workers_,
                          pending_.load(std::memory_order_relaxed));
    }

    void worker_loop() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            std::function<void()> task;
            if (queue_.try_pop(task)) {
                pending_.fetch_sub(1, std::memory_order_relaxed);
                active_.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();
                try {
                    task();
                } catch (...) {
                    failed_.fetch_add(1, std::memory_order_relaxed);
                }
                completed_.fetch_add(1, std::memory_order_relaxed);
                active_.fetch_sub(1, std::memory_order_relaxed);
                lock.lock();
                continue;
            }

            if (stopping_ && pending_.load(std::memory_order_relaxed) == 0) {
                break;
            }

            const bool woken = cv_.wait_for(
                lock, std::chrono::milliseconds(options_.idle_timeout_ms),
                [this] { return stopping_ || pending_.load(std::memory_order_relaxed) != 0; });
            if (!woken && workers_ > options_.min_workers &&
                pending_.load(std::memory_order_relaxed) == 0) {
                --workers_;
                TINYRPC_LOG_DEBUG("thread pool reclaimed an idle worker, %zu remain", workers_);
                idle_cv_.notify_all();
                return;
            }
        }
        --workers_;
        idle_cv_.notify_all();
    }

    Options options_;
    ::tinyrpc::util::internal::MpscQueue<std::function<void()>> queue_;
    std::atomic<bool> running_{false};
    bool stopping_ = false;    // guarded by mutex_
    std::size_t workers_ = 0;  // guarded by mutex_
    std::atomic<std::size_t> pending_{0};
    std::atomic<std::size_t> active_{0};
    std::atomic<std::uint64_t> completed_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> failed_{0};
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idle_cv_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_CONCURRENCY_THREAD_POOL_HPP
