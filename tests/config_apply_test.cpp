// Configuration adoption: the applier that turns a posted snapshot into changes in the
// components that are already running, and the two components that had to grow a live knob
// before anything could adopt one.
#include "tinyrpc/governance/internal/config_apply.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"

namespace {

using tinyrpc::governance::CircuitBreaker;
using tinyrpc::governance::ConfigApplier;
using tinyrpc::governance::TokenBucketRateLimiter;
using ::tinyrpc::governance::internal::attach_circuit_breaker;
using ::tinyrpc::governance::internal::attach_rate_limiter;

TEST(ConfigApplierTest, AppliesTheKeysItKnowsAndNamesTheRest) {
    ConfigApplier applier;
    std::map<std::string, std::string> seen;
    applier.on("a", [&seen](std::uint64_t, std::string_view value) { seen["a"] = value; });
    applier.on("b", [&seen](std::uint64_t, std::string_view value) { seen["b"] = value; });

    const std::map<std::string, std::string> config{{"a", "1"}, {"b", "\"text\""}, {"c", "3"}};
    const ConfigApplier::Result result = applier.apply(9, config);

    EXPECT_EQ(result.version, 9U);
    EXPECT_EQ(result.adopted, 2U);
    EXPECT_EQ(seen.size(), 2U);
    EXPECT_EQ(seen["b"], "\"text\"");
    ASSERT_EQ(result.unadopted.size(), 1U);
    EXPECT_EQ(result.unadopted[0], "c");
}

// The point of E4: a breaker built at startup keeps the threshold it was built with unless
// something adopts the new one. Here it is built first, the change arrives afterwards, and
// the breaker opens on the new count.
TEST(ConfigApplierTest, ABreakerBuiltBeforeTheChangeAnswersWithTheNewThreshold) {
    auto breaker = std::make_shared<CircuitBreaker>();
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_circuit_breaker(applier, breaker);

    for (int index = 0; index < 4; ++index) {
        breaker->on_failure(1000);
    }
    EXPECT_EQ(breaker->state(), CircuitBreaker::State::Closed);
    EXPECT_EQ(breaker->failure_threshold(), 5U);

    const ConfigApplier::Result result =
        applier.apply(1, {{"circuit_breaker.failure_threshold", "5"}});
    EXPECT_EQ(result.adopted, 1U);
    EXPECT_EQ(result.unadopted.size(), 0U);

    breaker->on_failure(1000);
    EXPECT_EQ(breaker->state(), CircuitBreaker::State::Open);
    EXPECT_EQ(breaker->failure_threshold(), 5U);

    // And a lower threshold takes effect the same way once the breaker has closed again.
    breaker->on_success();
    applier.apply(2, {{"circuit_breaker.failure_threshold", "2"}});
    breaker->on_failure(2000);
    breaker->on_failure(2000);
    EXPECT_EQ(breaker->state(), CircuitBreaker::State::Open);
    EXPECT_EQ(breaker->failure_threshold(), 2U);
}

TEST(ConfigApplierTest, ABucketAdoptsANewRateWithoutHandingEverybodyAFreshBurst) {
    auto limiter = std::make_shared<TokenBucketRateLimiter>(0.0, 1.0);
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_rate_limiter(applier, limiter);

    EXPECT_TRUE(limiter->try_acquire(0));
    EXPECT_FALSE(limiter->try_acquire(1000));

    applier.apply(1, {{"rate_limiter.rate_per_second", "1000000"}});
    EXPECT_DOUBLE_EQ(limiter->rate_per_second(), 1000000.0);
    // Thirty milliseconds at a million tokens a second is well past one token, and the
    // bucket did not refill to its ceiling on the change alone.
    EXPECT_TRUE(limiter->try_acquire(1030));
}

TEST(ConfigApplierTest, IgnoresAValueItCannotParse) {
    auto breaker = std::make_shared<CircuitBreaker>();
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_circuit_breaker(applier, breaker);
    const std::uint32_t window_before = breaker->open_duration_ms();

    applier.apply(1, {{"circuit_breaker.failure_threshold", "many"}});
    applier.apply(2, {{"circuit_breaker.failure_threshold", "0"}});
    EXPECT_EQ(breaker->failure_threshold(), 5U);

    applier.apply(3, {{"circuit_breaker.open_window_ms", "\"soon\""}});
    EXPECT_EQ(breaker->open_duration_ms(), window_before);
}

TEST(ConfigApplierTest, ReportsKeysWithNoAdopterAtAll) {
    ConfigApplier applier;
    const ConfigApplier::Result result = applier.apply(
        3,
        {{"circuit_breaker.failure_threshold", "2"}, {"load_balancer.isolation_window_ms", "500"}});
    EXPECT_EQ(result.adopted, 0U);
    EXPECT_EQ(result.unadopted.size(), 2U);
    EXPECT_EQ(applier.adopter_count(), 0U);
}

// The duration is read when a window opens, so a window already open keeps the value it
// was decided with and the next one uses the new duration.
TEST(ConfigApplierTest, AnOpenWindowKeepsTheDurationItWasDecidedWith) {
    auto breaker = std::make_shared<CircuitBreaker>();
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_circuit_breaker(applier, breaker);

    breaker->set_failure_threshold(1);
    breaker->on_failure(1000);
    EXPECT_EQ(breaker->state(), CircuitBreaker::State::Open);
    applier.apply(1, {{"circuit_breaker.open_window_ms", "1"}});
    EXPECT_EQ(breaker->open_duration_ms(), 1U);
    // The window that was already open was decided with the old duration, so it is still
    // open a millisecond later.
    EXPECT_FALSE(breaker->allow(1001));
    // A window opened after the change uses the new duration.
    breaker->on_failure(2000);
    EXPECT_TRUE(breaker->allow(2002));
}

}  // namespace
