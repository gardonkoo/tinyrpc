#include "tinyrpc/governance/rate_limiter.hpp"

#include <gtest/gtest.h>

namespace {

using tinyrpc::governance::TokenBucketRateLimiter;

TEST(RateLimiterTest, StartsFullAndAllowsBurst) {
    TokenBucketRateLimiter limiter(1000.0, 2.0);
    EXPECT_EQ(limiter.burst_capacity(), 2.0);
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_FALSE(limiter.try_acquire(0));
    EXPECT_EQ(limiter.rejected_count(), 1U);
}

TEST(RateLimiterTest, RefillsOverTime) {
    TokenBucketRateLimiter limiter(1000.0, 2.0);
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_FALSE(limiter.try_acquire(0));

    // 1000 tokens per second means one token per millisecond.
    EXPECT_TRUE(limiter.try_acquire(1));
    EXPECT_FALSE(limiter.try_acquire(1));
    EXPECT_TRUE(limiter.try_acquire(2));
}

TEST(RateLimiterTest, RefillClampsAtCapacity) {
    TokenBucketRateLimiter limiter(10.0, 5.0);
    EXPECT_DOUBLE_EQ(limiter.available(0), 5.0);
    EXPECT_DOUBLE_EQ(limiter.available(1000000), 5.0);
}

TEST(RateLimiterTest, TimeGoingBackwardsDoesNotRefill) {
    TokenBucketRateLimiter limiter(1000.0, 1.0);
    EXPECT_TRUE(limiter.try_acquire(100));
    EXPECT_FALSE(limiter.try_acquire(100));
    EXPECT_FALSE(limiter.try_acquire(50));
    EXPECT_DOUBLE_EQ(limiter.available(50), 0.0);
}

TEST(RateLimiterTest, ZeroRateNeverRefills) {
    TokenBucketRateLimiter limiter(0.0, 1.0);
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_DOUBLE_EQ(limiter.available(60000), 0.0);
    EXPECT_FALSE(limiter.try_acquire(60000));
}

TEST(RateLimiterTest, InvalidConfigurationIsClamped) {
    TokenBucketRateLimiter limiter(-5.0, 0.0);
    EXPECT_EQ(limiter.rate_per_second(), 0.0);
    EXPECT_EQ(limiter.burst_capacity(), 1.0);
    EXPECT_TRUE(limiter.try_acquire(0));
    EXPECT_FALSE(limiter.try_acquire(0));
}

TEST(RateLimiterTest, FractionalCostsAndZeroCost) {
    TokenBucketRateLimiter limiter(100.0, 1.0);
    EXPECT_TRUE(limiter.try_acquire(0, 0.5));
    EXPECT_TRUE(limiter.try_acquire(0, 0.5));
    EXPECT_FALSE(limiter.try_acquire(0, 0.1));
    EXPECT_TRUE(limiter.try_acquire(0, 0.0));
    EXPECT_FALSE(limiter.try_acquire(0, 0.1));
}

}  // namespace
