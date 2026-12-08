#include "tinyrpc/concurrency/thread_pool.hpp"

#include <atomic>
#include <chrono>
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

    constexpr int THREAD_COUNT = 4;
    constexpr int TASKS_PER_THREAD = 500;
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

    std::atomic<bool> release{false};
    ASSERT_TRUE(pool.submit([&release] {
                        while (!release.load(std::memory_order_acquire)) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    })
                    .has_value());

    std::size_t accepted = 0;
    std::size_t rejected = 0;
    for (int index = 0; index < 100; ++index) {
        const auto result = pool.submit([] {});
        if (result.has_value()) {
            ++accepted;
        } else {
            ++rejected;
            EXPECT_EQ(result.error(), ErrorCode::RESOURCE_EXHAUSTED);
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

}  // namespace
