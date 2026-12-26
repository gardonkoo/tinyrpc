#include "tinyrpc/concurrency/thread_pool.hpp"

#include <atomic>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::ThreadPool;

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

// Retries while the bounded queue is full; any other error is fatal.
bool submit_with_retry(ThreadPool& pool, const std::function<void()>& task) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto result = pool.submit(task);
        if (result.has_value()) {
            return true;
        }
        if (result.error() != ErrorCode::RESOURCE_EXHAUSTED) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

TEST(ThreadPoolTest, RejectsSubmitBeforeStart) {
    ThreadPool pool;
    const auto result = pool.submit([] {});
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::THREAD_POOL_NOT_RUNNING);
}

TEST(ThreadPoolTest, RunsAllSubmittedTasks) {
    ThreadPool pool({1, 4, 256, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<int> counter{0};
    for (int index = 0; index < 500; ++index) {
        ASSERT_TRUE(submit_with_retry(
            pool, [&counter] { counter.fetch_add(1, std::memory_order_relaxed); }));
    }
    ASSERT_TRUE(wait_until([&counter] { return counter.load() == 500; }, std::chrono::seconds(5)));
    pool.stop();

    EXPECT_EQ(counter.load(), 500);
    EXPECT_EQ(pool.completed_count(), 500U);
    EXPECT_EQ(pool.pending_count(), 0U);
}

TEST(ThreadPoolTest, ConcurrentSubmittersLoseNothing) {
    ThreadPool pool({2, 8, 1024, 50});
    ASSERT_TRUE(pool.start().has_value());

    static constexpr int THREAD_COUNT = 4;
    static constexpr int TASKS_PER_THREAD = 500;
    std::atomic<int> counter{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> submitters;
    submitters.reserve(THREAD_COUNT);
    for (int worker = 0; worker < THREAD_COUNT; ++worker) {
        submitters.emplace_back([&pool, &counter, &go] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int index = 0; index < TASKS_PER_THREAD; ++index) {
                const bool queued = submit_with_retry(
                    pool, [&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
                EXPECT_TRUE(queued);
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (std::thread& submitter : submitters) {
        submitter.join();
    }

    ASSERT_TRUE(wait_until([&counter] { return counter.load() == THREAD_COUNT * TASKS_PER_THREAD; },
                           std::chrono::seconds(10)));
    pool.stop();
    EXPECT_EQ(counter.load(), THREAD_COUNT * TASKS_PER_THREAD);
}

TEST(ThreadPoolTest, RejectsWhenQueueIsFull) {
    ThreadPool pool({1, 1, 64, 1000});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    ASSERT_TRUE(pool.submit([&parked, &release] {
                        parked.store(true, std::memory_order_release);
                        while (!release.load(std::memory_order_acquire)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    })
                    .has_value());
    // The assertions below compare the count a refusal leaves behind with the one it found,
    // which only holds while nobody drains the queue. The sole worker must therefore be
    // observed inside the parked task before the fill starts; otherwise it takes the parked
    // task out of the queue in the middle of the loop and legitimately lowers the count.
    ASSERT_TRUE(wait_until([&parked] { return parked.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));

    std::size_t accepted = 0;
    std::size_t rejected = 0;
    for (int index = 0; index < 100; ++index) {
        const std::size_t before = pool.pending_count();
        const auto result = pool.submit([] {});
        if (result.has_value()) {
            ++accepted;
        } else {
            ++rejected;
            EXPECT_EQ(result.error(), ErrorCode::RESOURCE_EXHAUSTED);
            // A refusal counts nothing: the task never entered the queue, so the count a
            // rejected submit leaves behind is the one it found.
            EXPECT_EQ(pool.pending_count(), before);
        }
    }
    EXPECT_GT(rejected, 0U);
    EXPECT_EQ(pool.rejected_count(), rejected);
    EXPECT_LE(accepted, 64U);

    release.store(true, std::memory_order_release);
    pool.stop();
}

TEST(ThreadPoolTest, GrowsToMaxWorkersUnderBacklog) {
    ThreadPool pool({1, 4, 1024, 200});
    ASSERT_TRUE(pool.start().has_value());
    EXPECT_EQ(pool.worker_count(), 1U);

    std::atomic<bool> release{false};
    for (int index = 0; index < 40; ++index) {
        ASSERT_TRUE(pool.submit([&release] {
                            while (!release.load(std::memory_order_acquire)) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                        })
                        .has_value());
    }

    ASSERT_TRUE(wait_until([&pool] { return pool.worker_count() >= 2; }, std::chrono::seconds(3)));
    EXPECT_LE(pool.worker_count(), 4U);

    release.store(true, std::memory_order_release);
    pool.stop();
}

TEST(ThreadPoolTest, ShrinksBackToFloorWhenIdle) {
    ThreadPool pool({1, 4, 512, 20});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> release{false};
    for (int index = 0; index < 40; ++index) {
        ASSERT_TRUE(pool.submit([&release] {
                            while (!release.load(std::memory_order_acquire)) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                        })
                        .has_value());
    }
    ASSERT_TRUE(wait_until([&pool] { return pool.worker_count() > 1; }, std::chrono::seconds(3)));

    release.store(true, std::memory_order_release);
    ASSERT_TRUE(
        wait_until([&pool] { return pool.completed_count() == 40; }, std::chrono::seconds(5)));
    ASSERT_TRUE(wait_until([&pool] { return pool.worker_count() == 1; }, std::chrono::seconds(5)));
    pool.stop();
}

TEST(ThreadPoolTest, StopDrainsAcceptedTasks) {
    ThreadPool pool({2, 2, 512, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<int> counter{0};
    for (int index = 0; index < 300; ++index) {
        ASSERT_TRUE(pool.submit([&counter] { counter.fetch_add(1, std::memory_order_relaxed); })
                        .has_value());
    }
    pool.stop();

    EXPECT_EQ(counter.load(), 300);
    EXPECT_EQ(pool.worker_count(), 0U);
    EXPECT_FALSE(pool.running());

    const auto after_stop = pool.submit([] {});
    ASSERT_FALSE(after_stop.has_value());
    EXPECT_EQ(after_stop.error(), ErrorCode::THREAD_POOL_NOT_RUNNING);
}

TEST(ThreadPoolTest, CountsFailingTasksWithoutKillingWorkers) {
    ThreadPool pool({1, 2, 64, 50});
    ASSERT_TRUE(pool.start().has_value());

    ASSERT_TRUE(pool.submit([] { throw std::runtime_error("boom"); }).has_value());
    ASSERT_TRUE(
        wait_until([&pool] { return pool.completed_count() == 1; }, std::chrono::seconds(3)));
    EXPECT_EQ(pool.failed_count(), 1U);

    std::atomic<bool> ran{false};
    ASSERT_TRUE(pool.submit([&ran] { ran.store(true, std::memory_order_release); }).has_value());
    ASSERT_TRUE(wait_until([&ran] { return ran.load(std::memory_order_acquire); },
                           std::chrono::seconds(3)));
    pool.stop();
}

// A worker is not interruptible once it is inside a task, so a bounded stop has to report
// what it could not collect instead of waiting for it. The pool stays alive afterwards: its
// threads are detached, and the owner is the one that knows when they came back.
TEST(ThreadPoolTest, StopForReportsAWorkerThatIsStillInsideATask) {
    ThreadPool pool({1, 1, 4, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    ASSERT_TRUE(submit_with_retry(pool, [&parked, &release] {
        parked.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }));
    ASSERT_TRUE(wait_until([&parked] { return parked.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));

    const auto started = std::chrono::steady_clock::now();
    EXPECT_FALSE(pool.stop_for(std::chrono::milliseconds(20)));
    const auto waited = std::chrono::steady_clock::now() - started;
    EXPECT_LT(waited, std::chrono::seconds(5));
    // Stopping is already the decision: no new task is accepted while the old one runs.
    EXPECT_FALSE(pool.running());
    EXPECT_FALSE(pool.submit([] {}).has_value());

    release.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_until([&pool] { return pool.worker_count() == 0; }, std::chrono::seconds(5)));
}

// A stop that gives up is a decision, not a delay: the pool may be destroyed, and the state
// its remaining worker is still reading is kept alive by that worker instead. Starting again
// is refused for good, because the thread that outlived the stop belongs to a pool nobody
// will ever drain.
TEST(ThreadPoolTest, AStopThatGivesUpRetiresThePoolForGood) {
    ThreadPool pool({1, 1, 4, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    ASSERT_TRUE(submit_with_retry(pool, [&parked, &release] {
        parked.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }));
    ASSERT_TRUE(wait_until([&parked] { return parked.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));

    EXPECT_FALSE(pool.stop_for(std::chrono::milliseconds(20)));
    EXPECT_EQ(pool.start().error(), ErrorCode::THREAD_POOL_NOT_RUNNING);
    EXPECT_FALSE(pool.submit([] {}).has_value());
    EXPECT_FALSE(pool.stop_for(std::chrono::milliseconds(1)));

    release.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_until([&pool] { return pool.worker_count() == 0; }, std::chrono::seconds(5)));
}

// The case the abandoned state exists for: the pool object goes away while its last worker is
// still inside caller code. Nothing the worker reads may belong to the destroyed object, so the
// task has to run to completion and report it without touching freed memory.
TEST(ThreadPoolTest, ADestroyedPoolLeavesItsWorkerWithStateItStillOwns) {
    auto pool = std::make_unique<ThreadPool>(ThreadPool::Options{1, 1, 4, 50});
    ASSERT_TRUE(pool->start().has_value());

    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    std::atomic<int> finished{0};
    ASSERT_TRUE(submit_with_retry(*pool, [&parked, &release, &finished] {
        parked.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        finished.store(1, std::memory_order_release);
    }));
    ASSERT_TRUE(wait_until([&parked] { return parked.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));

    EXPECT_FALSE(pool->stop_for(std::chrono::milliseconds(20)));
    pool.reset();

    release.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_until([&finished] { return finished.load(std::memory_order_acquire) == 1; },
                           std::chrono::seconds(5)));
}

// Nothing to collect is a success, not a timeout: the same call on an idle pool returns
// true, and calling it twice is not an error.
TEST(ThreadPoolTest, StopForJoinsAnIdlePool) {
    ThreadPool pool({2, 2, 16, 50});
    ASSERT_TRUE(pool.start().has_value());
    EXPECT_TRUE(pool.stop_for(std::chrono::milliseconds(500)));
    EXPECT_EQ(pool.worker_count(), 0U);
    EXPECT_TRUE(pool.stop_for(std::chrono::milliseconds(500)));
}

// The gate closes when the stop begins, not when it ends: a stop that has not collected its
// workers yet must already refuse new work, or a submit could slip in behind the drain and
// sit in a queue no worker will ever visit again.
TEST(ThreadPoolTest, StopClosesAdmissionBeforeItDrains) {
    ThreadPool pool({1, 1, 8, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> parked{false};
    std::atomic<bool> release{false};
    ASSERT_TRUE(pool.submit([&parked, &release] {
                        parked.store(true, std::memory_order_release);
                        while (!release.load(std::memory_order_acquire)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    })
                    .has_value());
    ASSERT_TRUE(wait_until([&parked] { return parked.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));

    std::thread stopper([&pool] { pool.stop(); });
    ASSERT_TRUE(wait_until([&pool] { return !pool.running(); }, std::chrono::seconds(5)));

    const auto during_stop = pool.submit([] {});
    ASSERT_FALSE(during_stop.has_value());
    EXPECT_EQ(during_stop.error(), ErrorCode::THREAD_POOL_NOT_RUNNING);
    // A start() that arrives mid-drain must not inherit the workers the drain is still
    // collecting, so it refuses instead of spawning alongside them.
    const auto restarted = pool.start();
    ASSERT_FALSE(restarted.has_value());
    EXPECT_EQ(restarted.error(), ErrorCode::THREAD_POOL_NOT_RUNNING);

    release.store(true, std::memory_order_release);
    stopper.join();
    EXPECT_EQ(pool.worker_count(), 0U);
}

// Every task admitted before the gate closed runs; nothing is counted that no worker will
// pop, and the pending count never wraps. Both halves used to be possible: admission was
// decided on a flag read outside the lock, and the count was incremented after the push.
TEST(ThreadPoolTest, AStopRaceLosesNoTaskAndNeverWrapsThePendingCount) {
    ThreadPool pool({2, 8, 4096, 50});
    ASSERT_TRUE(pool.start().has_value());

    std::atomic<bool> watching{true};
    std::atomic<bool> wrapped{false};
    std::thread watcher([&pool, &watching, &wrapped] {
        while (watching.load(std::memory_order_acquire)) {
            if (pool.pending_count() > (std::size_t{1} << 40)) {
                wrapped.store(true, std::memory_order_release);
            }
            std::this_thread::yield();
        }
    });

    static constexpr int SUBMITTER_COUNT = 4;
    static constexpr int TASKS_PER_SUBMITTER = 2000;
    std::atomic<std::size_t> accepted{0};
    std::atomic<std::size_t> refused{0};
    std::vector<std::thread> submitters;
    submitters.reserve(SUBMITTER_COUNT);
    for (int worker = 0; worker < SUBMITTER_COUNT; ++worker) {
        submitters.emplace_back([&pool, &accepted, &refused] {
            for (int index = 0; index < TASKS_PER_SUBMITTER; ++index) {
                const auto result = pool.submit([] {});
                if (result.has_value()) {
                    accepted.fetch_add(1, std::memory_order_relaxed);
                } else if (result.error() == ErrorCode::THREAD_POOL_NOT_RUNNING ||
                           result.error() == ErrorCode::RESOURCE_EXHAUSTED) {
                    refused.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    pool.stop();
    for (std::thread& submitter : submitters) {
        submitter.join();
    }
    watching.store(false, std::memory_order_release);
    watcher.join();

    EXPECT_FALSE(wrapped.load(std::memory_order_acquire));
    EXPECT_EQ(pool.pending_count(), 0U);
    // Everything the pool said yes to was run before stop() returned, and every submission
    // got a verdict.
    EXPECT_EQ(pool.completed_count(), accepted.load(std::memory_order_relaxed));
    EXPECT_EQ(accepted.load(std::memory_order_relaxed) + refused.load(std::memory_order_relaxed),
              static_cast<std::size_t>(SUBMITTER_COUNT) * TASKS_PER_SUBMITTER);
}

// A stop() that runs on one of the pool's own workers cannot wait for itself: that worker is one
// of the threads it would be waiting for, so the call would only ever return if the task it is
// inside returned first. It closes admission and returns, and the pool is not retired by that --
// once the worker leaves its loop, starting again is allowed.
TEST(ThreadPoolTest, StopsFromInsideATaskInsteadOfWaitingForItself) {
    // Deliberately leaked when this fails: a regression here is the task never returning, and
    // the destructor would be the second thread waiting for it, with no deadline either.
    auto* pool = new ThreadPool(ThreadPool::Options{1, 1, 8, 50});
    ASSERT_TRUE(pool->start().has_value());

    std::atomic<bool> returned{false};
    std::atomic<bool> ran{false};
    ASSERT_TRUE(pool->submit([pool, &returned] {
                        pool->stop();
                        returned.store(true, std::memory_order_release);
                    })
                    .has_value());
    ASSERT_TRUE(wait_until([&returned] { return returned.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)))
        << "stop() on a worker waited for the worker it was called on";

    // Stopping from the outside is what proves the worker left the loop, and a start() after it
    // must still work: the self-stop closed the gate, it did not retire the pool.
    pool->stop();
    EXPECT_EQ(pool->worker_count(), 0U);
    ASSERT_TRUE(pool->start().has_value());
    ASSERT_TRUE(pool->submit([&ran] { ran.store(true, std::memory_order_release); }).has_value());
    ASSERT_TRUE(wait_until([&ran] { return ran.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));
    delete pool;
}

// The destructor is the same stop(): a pool destroyed from inside its own task returns instead of
// waiting, and the state that worker is still holding keeps the pool's core alive until it does.
TEST(ThreadPoolTest, DestroyingThePoolFromInsideATaskReturns) {
    auto* pool = new ThreadPool(ThreadPool::Options{1, 1, 8, 50});
    ASSERT_TRUE(pool->start().has_value());

    std::atomic<bool> returned{false};
    ASSERT_TRUE(pool->submit([pool, &returned] {
                        delete pool;
                        returned.store(true, std::memory_order_release);
                    })
                    .has_value());
    EXPECT_TRUE(wait_until([&returned] { return returned.load(std::memory_order_acquire); },
                           std::chrono::seconds(5)));
}

}  // namespace
