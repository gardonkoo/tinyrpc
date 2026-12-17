#include "tinyrpc/memory/memory_pool.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::MemoryBlock;
using tinyrpc::MemoryPool;

TEST(MemoryPoolTest, AcquireReturnsWritableBlock) {
    MemoryPool pool;
    auto block = pool.acquire();
    ASSERT_TRUE(block.has_value());
    ASSERT_TRUE(static_cast<bool>(*block));

    EXPECT_EQ(block->size(), tinyrpc::MEMORY_POOL_BLOCK_SIZE);
    EXPECT_EQ(block->view().size(), tinyrpc::MEMORY_POOL_BLOCK_SIZE);
    ASSERT_NE(block->data(), nullptr);

    for (std::size_t index = 0; index < block->size(); ++index) {
        block->data()[index] = static_cast<std::uint8_t>(index & 0xFFU);
    }
    EXPECT_EQ(block->data()[7], 7U);
    EXPECT_EQ(block->view()[300], static_cast<std::uint8_t>(300 & 0xFF));
}

TEST(MemoryPoolTest, PreallocatesConfiguredBlocks) {
    MemoryPool pool({512, 1024});
    EXPECT_EQ(pool.total_block_count(), 512U);
    EXPECT_EQ(pool.free_block_count(), 512U);
    EXPECT_EQ(pool.in_use_block_count(), 0U);
    EXPECT_EQ(pool.grow_count(), 2U);
}

TEST(MemoryPoolTest, DestructorReturnsBlock) {
    MemoryPool pool({256, 512});
    const std::size_t before = pool.free_block_count();
    {
        auto block = pool.acquire();
        ASSERT_TRUE(block.has_value());
        EXPECT_EQ(pool.free_block_count(), before - 1);
        EXPECT_EQ(pool.in_use_block_count(), 1U);
    }
    EXPECT_EQ(pool.free_block_count(), before);
    EXPECT_EQ(pool.in_use_block_count(), 0U);
    EXPECT_EQ(pool.invalid_release_count(), 0U);
}

TEST(MemoryPoolTest, ExplicitReleaseIsIdempotentPerHandle) {
    MemoryPool pool({256, 512});
    auto block = pool.acquire();
    ASSERT_TRUE(block.has_value());

    EXPECT_TRUE(block->release().has_value());
    EXPECT_FALSE(static_cast<bool>(*block));
    EXPECT_EQ(pool.free_block_count(), 256U);

    const auto second = block->release();
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::MEMORY_POOL_INVALID_BLOCK);
    // The handle refuses locally, so the pool never sees a double release.
    EXPECT_EQ(pool.invalid_release_count(), 0U);
}

TEST(MemoryPoolTest, MovesOwnershipBetweenHandles) {
    MemoryPool pool({256, 512});
    auto first = pool.acquire();
    ASSERT_TRUE(first.has_value());

    MemoryBlock moved = std::move(*first);
    EXPECT_FALSE(static_cast<bool>(*first));
    EXPECT_TRUE(static_cast<bool>(moved));

    MemoryBlock assigned;
    assigned = std::move(moved);
    EXPECT_FALSE(static_cast<bool>(moved));  // NOLINT(bugprone-use-after-move)
    EXPECT_TRUE(static_cast<bool>(assigned));
    EXPECT_EQ(pool.in_use_block_count(), 1U);

    assigned.reset();
    EXPECT_EQ(pool.in_use_block_count(), 0U);
    EXPECT_EQ(pool.free_block_count(), 256U);
}

TEST(MemoryPoolTest, ExhaustsAtConfiguredCap) {
    MemoryPool pool({256, 512});
    std::vector<MemoryBlock> blocks;
    blocks.reserve(512);
    for (int index = 0; index < 512; ++index) {
        auto block = pool.acquire();
        ASSERT_TRUE(block.has_value()) << "block " << index;
        blocks.push_back(std::move(*block));
    }

    const auto exhausted = pool.acquire();
    ASSERT_FALSE(exhausted.has_value());
    EXPECT_EQ(exhausted.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(pool.total_block_count(), 512U);
    EXPECT_EQ(pool.max_block_count(), 512U);
    EXPECT_EQ(pool.in_use_block_count(), 512U);
}

TEST(MemoryPoolTest, ReusesReleasedBlockWhenFull) {
    MemoryPool pool({256, 256});
    std::vector<MemoryBlock> blocks;
    for (int index = 0; index < 256; ++index) {
        auto block = pool.acquire();
        ASSERT_TRUE(block.has_value());
        blocks.push_back(std::move(*block));
    }
    ASSERT_FALSE(pool.acquire().has_value());

    blocks.pop_back();
    auto reused = pool.acquire();
    ASSERT_TRUE(reused.has_value());
    EXPECT_EQ(pool.grow_count(), 1U);
    EXPECT_EQ(pool.total_block_count(), 256U);
}

TEST(MemoryPoolTest, GrowsOnDemandUntilCap) {
    MemoryPool pool({256, 1024});
    std::vector<MemoryBlock> blocks;
    for (int index = 0; index < 300; ++index) {
        auto block = pool.acquire();
        ASSERT_TRUE(block.has_value()) << "block " << index;
        blocks.push_back(std::move(*block));
    }
    EXPECT_EQ(pool.total_block_count(), 512U);
    EXPECT_EQ(pool.grow_count(), 2U);
    EXPECT_EQ(pool.in_use_block_count(), 300U);
}

TEST(MemoryPoolTest, ConcurrentAcquireReleaseKeepsAccounting) {
    MemoryPool pool({256, 4096});
    static constexpr int THREAD_COUNT = 4;
    static constexpr int ROUNDS = 2000;
    std::atomic<int> failures{0};

    std::vector<std::thread> workers;
    workers.reserve(THREAD_COUNT);
    for (int worker = 0; worker < THREAD_COUNT; ++worker) {
        workers.emplace_back([&pool, &failures] {
            for (int round = 0; round < ROUNDS; ++round) {
                auto block = pool.acquire();
                if (!block.has_value()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                block->data()[0] = static_cast<std::uint8_t>(round & 0xFF);
                if (block->view()[0] != static_cast<std::uint8_t>(round & 0xFF)) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(pool.in_use_block_count(), 0U);
    EXPECT_EQ(pool.invalid_release_count(), 0U);
    EXPECT_EQ(pool.free_block_count(), pool.total_block_count());
}

}  // namespace
