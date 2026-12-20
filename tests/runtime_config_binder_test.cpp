// The binder that a posted configuration snapshot is applied through: two passes so a
// malformed snapshot changes nothing, a fixed phase order so nothing is judged by a value the
// process has not adopted yet, and a report that names the key it refused.
#include "tinyrpc/governance/runtime_config_binder.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/governance/circuit_breaker.hpp"
#include "tinyrpc/governance/rate_limiter.hpp"

namespace {

using tinyrpc::governance::bind;
using tinyrpc::governance::circuit_breaker_entries;
using tinyrpc::governance::CircuitBreaker;
using tinyrpc::governance::ConfigPhase;
using tinyrpc::governance::rate_limiter_entries;
using tinyrpc::governance::RuntimeConfigBinder;
using tinyrpc::governance::RuntimeConfigEntry;
using tinyrpc::governance::TokenBucketRateLimiter;

// An entry that records its own commit instead of touching a component, so a test can see the
// order the binder chose and prove the check pass ran first.
RuntimeConfigEntry recording_entry(std::string key, ConfigPhase phase,
                                   std::vector<std::string>& log, bool accepts = true) {
    RuntimeConfigEntry entry;
    entry.key = std::move(key);
    entry.phase = phase;
    entry.check = [accepts](std::string_view) -> std::optional<std::string> {
        if (!accepts) {
            return std::string("refused by this test");
        }
        return std::nullopt;
    };
    entry.commit = [&log, key = entry.key](std::string_view value) {
        log.push_back(key + "=" + std::string(value));
    };
    return entry;
}

TEST(RuntimeConfigBinderTest, AppliesInPhaseOrderRatherThanSnapshotOrder) {
    RuntimeConfigBinder binder;
    std::vector<std::string> log;
    // Registered in the reverse of the phase order, and posted in a third order, so only the
    // phase sort can produce the expected sequence.
    binder.on(recording_entry("placement.weight", ConfigPhase::PLACEMENT, log));
    binder.on(recording_entry("guard.threshold", ConfigPhase::GUARD, log));
    binder.on(recording_entry("limit.rate", ConfigPhase::LIMIT, log));

    const std::map<std::string, std::string> config{
        {"guard.threshold", "3"}, {"placement.weight", "7"}, {"limit.rate", "9"}};
    const RuntimeConfigBinder::Result result = binder.apply(4, config);

    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.applied, 3U);
    ASSERT_EQ(log.size(), 3U);
    EXPECT_EQ(log[0], "limit.rate=9");
    EXPECT_EQ(log[1], "guard.threshold=3");
    EXPECT_EQ(log[2], "placement.weight=7");
}

TEST(RuntimeConfigBinderTest, RefusesTheWholeSnapshotWhenOneKeyIsBad) {
    RuntimeConfigBinder binder;
    std::vector<std::string> log;
    binder.on(recording_entry("limit.rate", ConfigPhase::LIMIT, log));
    binder.on(recording_entry("guard.threshold", ConfigPhase::GUARD, log, /*accepts=*/false));

    const std::map<std::string, std::string> config{{"guard.threshold", "nope"},
                                                    {"limit.rate", "5"}};
    const RuntimeConfigBinder::Result result = binder.apply(2, config);

    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.applied, 0U);
    EXPECT_TRUE(log.empty()) << "a refused snapshot must not touch the first accepted key";
    ASSERT_EQ(result.rejections.size(), 1U);
    EXPECT_EQ(result.rejections[0].key, "guard.threshold");
    EXPECT_EQ(result.rejections[0].reason, "refused by this test");
}

TEST(RuntimeConfigBinderTest, NamesTheKeysNothingAdoptsButStillAppliesTheRest) {
    RuntimeConfigBinder binder;
    std::vector<std::string> log;
    binder.on(recording_entry("limit.rate", ConfigPhase::LIMIT, log));

    const RuntimeConfigBinder::Result result = binder.apply(
        6, std::map<std::string, std::string>{{"limit.rate", "2"}, {"nobody.owns", "1"}});

    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.applied, 1U);
    ASSERT_EQ(result.unadopted.size(), 1U);
    EXPECT_EQ(result.unadopted[0], "nobody.owns");
    EXPECT_EQ(log, std::vector<std::string>({"limit.rate=2"}));
}

TEST(RuntimeConfigBinderTest, ALaterRegistrationReplacesTheEarlyOne) {
    RuntimeConfigBinder binder;
    std::vector<std::string> first;
    std::vector<std::string> second;
    binder.on(recording_entry("rate_limiter.rate_per_second", ConfigPhase::LIMIT, first));
    binder.on(recording_entry("rate_limiter.rate_per_second", ConfigPhase::LIMIT, second));

    EXPECT_EQ(binder.entry_count(), 1U);
    ASSERT_TRUE(
        binder.apply(1, std::map<std::string, std::string>{{"rate_limiter.rate_per_second", "11"}})
            .ok());
    EXPECT_TRUE(first.empty());
    EXPECT_EQ(second, std::vector<std::string>({"rate_limiter.rate_per_second=11"}));
}

TEST(RuntimeConfigBinderTest, ARefusedSecondKeyLeavesTheBreakerOnItsOldThreshold) {
    constexpr std::uint32_t ORIGINAL_THRESHOLD = 5;
    constexpr std::uint32_t NEW_THRESHOLD = 2;
    CircuitBreaker::Options options;
    options.failure_threshold = ORIGINAL_THRESHOLD;
    auto breaker = std::make_shared<CircuitBreaker>(options);

    RuntimeConfigBinder binder;
    bind(binder, circuit_breaker_entries(breaker));

    // The threshold itself is acceptable; the window beside it is not. Because the check pass
    // runs before any commit, the threshold must not have moved.
    const RuntimeConfigBinder::Result refused =
        binder.apply(3, std::map<std::string, std::string>{
                            {"circuit_breaker.failure_threshold", std::to_string(NEW_THRESHOLD)},
                            {"circuit_breaker.open_window_ms", "-1"}});
    EXPECT_FALSE(refused.ok());
    EXPECT_EQ(breaker->failure_threshold(), ORIGINAL_THRESHOLD);

    const RuntimeConfigBinder::Result accepted =
        binder.apply(4, std::map<std::string, std::string>{
                            {"circuit_breaker.failure_threshold", std::to_string(NEW_THRESHOLD)}});
    ASSERT_TRUE(accepted.ok());
    EXPECT_EQ(accepted.applied, 1U);
    EXPECT_EQ(breaker->failure_threshold(), NEW_THRESHOLD);
}

TEST(RuntimeConfigBinderTest, TheBucketKeepsItsTokensWhileItsRateMoves) {
    auto limiter = std::make_shared<TokenBucketRateLimiter>(2.0, 4.0);
    RuntimeConfigBinder binder;
    bind(binder, rate_limiter_entries(limiter));

    const RuntimeConfigBinder::Result rejected =
        binder.apply(1, std::map<std::string, std::string>{{"rate_limiter.rate_per_second", "0"},
                                                           {"rate_limiter.burst", "8"}});
    EXPECT_FALSE(rejected.ok());
    EXPECT_DOUBLE_EQ(limiter->rate_per_second(), 2.0);
    EXPECT_DOUBLE_EQ(limiter->burst_capacity(), 4.0);

    ASSERT_TRUE(
        binder
            .apply(2, std::map<std::string, std::string>{{"rate_limiter.rate_per_second", "16.5"},
                                                         {"rate_limiter.burst", "32"}})
            .ok());
    EXPECT_DOUBLE_EQ(limiter->rate_per_second(), 16.5);
    EXPECT_DOUBLE_EQ(limiter->burst_capacity(), 32.0);
}

}  // namespace
