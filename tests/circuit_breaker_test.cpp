#include "tinyrpc/governance/circuit_breaker.hpp"

#include <cstdint>

#include <gtest/gtest.h>

namespace {

using tinyrpc::governance::CircuitBreaker;

TEST(CircuitBreakerTest, StartsClosedAndAllowsTraffic) {
    CircuitBreaker breaker;
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Closed);
    EXPECT_TRUE(breaker.allow(0));
    EXPECT_EQ(breaker.rejected_count(), 0U);
}

TEST(CircuitBreakerTest, OpensAfterThresholdAndRejects) {
    CircuitBreaker breaker(CircuitBreaker::Options{2, 1000});
    breaker.on_failure(10);
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Closed);
    breaker.on_failure(20);
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Open);
    EXPECT_EQ(breaker.consecutive_failures(), 2U);

    EXPECT_FALSE(breaker.allow(500));
    EXPECT_FALSE(breaker.allow(999));
    EXPECT_EQ(breaker.rejected_count(), 2U);
    EXPECT_EQ(breaker.open_count(), 1U);
}

TEST(CircuitBreakerTest, HalfOpenAllowsOneProbe) {
    CircuitBreaker breaker(CircuitBreaker::Options{1, 1000});
    breaker.on_failure(0);
    ASSERT_EQ(breaker.state(), CircuitBreaker::State::Open);

    EXPECT_TRUE(breaker.allow(1000));
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::HalfOpen);
    EXPECT_FALSE(breaker.allow(1000));
    EXPECT_FALSE(breaker.allow(1100));
}

TEST(CircuitBreakerTest, FailedProbeReopens) {
    CircuitBreaker breaker(CircuitBreaker::Options{1, 500});
    breaker.on_failure(0);
    ASSERT_TRUE(breaker.allow(500));
    ASSERT_EQ(breaker.state(), CircuitBreaker::State::HalfOpen);

    breaker.on_failure(500);
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Open);
    EXPECT_FALSE(breaker.allow(999));
    EXPECT_TRUE(breaker.allow(1000));
}

TEST(CircuitBreakerTest, SuccessfulProbeCloses) {
    CircuitBreaker breaker(CircuitBreaker::Options{2, 100});
    breaker.on_failure(0);
    breaker.on_failure(0);
    ASSERT_TRUE(breaker.allow(100));
    ASSERT_EQ(breaker.state(), CircuitBreaker::State::HalfOpen);

    breaker.on_success();
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Closed);
    EXPECT_EQ(breaker.consecutive_failures(), 0U);
    EXPECT_TRUE(breaker.allow(100));
    EXPECT_EQ(breaker.close_count(), 1U);
}

TEST(CircuitBreakerTest, ZeroThresholdIsNormalized) {
    CircuitBreaker breaker(CircuitBreaker::Options{0, 100});
    breaker.on_failure(0);
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Open);
}

TEST(CircuitBreakerTest, FailureCountResetsOnSuccess) {
    CircuitBreaker breaker(CircuitBreaker::Options{3, 100});
    breaker.on_failure(0);
    breaker.on_failure(0);
    breaker.on_success();
    EXPECT_EQ(breaker.consecutive_failures(), 0U);
    breaker.on_failure(0);
    EXPECT_EQ(breaker.state(), CircuitBreaker::State::Closed);
}

}  // namespace
