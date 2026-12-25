// The per identity quota: the bucket per caller, the fallback that keeps an unauthenticated
// deployment on its peer shed, the bounded table, and the live knobs an operator turns.
#include "tinyrpc/governance/identity_limiter.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/rpc/identity_limit.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::governance::ConfigApplier;
using tinyrpc::governance::IdentityLimitOptions;
using tinyrpc::governance::IdentityRateLimiter;
using ::tinyrpc::governance::internal::attach_identity_limiter;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::make_identity_limit_interceptor;

IdentityLimitOptions options_of(double rate, double burst, std::size_t keys = 8) {
    IdentityLimitOptions options;
    options.rate_per_second = rate;
    options.burst = burst;
    options.max_keys = keys;
    return options;
}

TEST(IdentityRateLimiterTest, OneBucketPerIdentityDoesNotTouchAnother) {
    IdentityRateLimiter limiter(options_of(1.0, 2.0));
    EXPECT_TRUE(limiter.allow_identity("tenant-a", "", 0));
    EXPECT_TRUE(limiter.allow_identity("tenant-a", "", 0));
    // tenant-a is empty now, tenant-b has never been charged.
    EXPECT_FALSE(limiter.allow_identity("tenant-a", "", 0));
    EXPECT_TRUE(limiter.allow_identity("tenant-b", "", 0));
    EXPECT_EQ(limiter.tracked_identities(), 2U);
    EXPECT_EQ(limiter.rejected_identities(), 1U);
}

TEST(IdentityRateLimiterTest, AnEmptyIdentityFallsBackToThePeer) {
    IdentityRateLimiter limiter(options_of(1.0, 1.0));
    // Two calls with no identity and the same peer share one bucket, so an unauthenticated
    // deployment keeps the per peer shed instead of gaining an unlimited path.
    EXPECT_TRUE(limiter.allow_identity("", "10.0.0.0/24", 0));
    EXPECT_FALSE(limiter.allow_identity("", "10.0.0.0/24", 0));
    // A different peer is a different bucket.
    EXPECT_TRUE(limiter.allow_identity("", "10.0.1.0/24", 0));
}

TEST(IdentityRateLimiterTest, AnEmptyIdentityAndPeerIsNotCharged) {
    // A transport that recorded no address at all has nothing to charge; refusing here would
    // punish a deployment for a metadata gap rather than for load.
    IdentityRateLimiter limiter(options_of(0.5, 1.0));
    for (std::size_t index = 0; index < 5; ++index) {
        EXPECT_TRUE(limiter.allow_identity("", "", 0));
    }
    EXPECT_EQ(limiter.tracked_identities(), 0U);
}

TEST(IdentityRateLimiterTest, RefillsOverTime) {
    IdentityRateLimiter limiter(options_of(2.0, 2.0));
    EXPECT_TRUE(limiter.allow_identity("tenant", "", 0));
    EXPECT_TRUE(limiter.allow_identity("tenant", "", 0));
    EXPECT_FALSE(limiter.allow_identity("tenant", "", 0));
    // Two tokens per second, so half a second restores one.
    EXPECT_TRUE(limiter.allow_identity("tenant", "", 500));
}

TEST(IdentityRateLimiterTest, TheTableEvictsTheLeastRecentlyUsedBucket) {
    IdentityRateLimiter limiter(options_of(100.0, 100.0, 2));
    EXPECT_TRUE(limiter.allow_identity("a", "", 10));
    EXPECT_TRUE(limiter.allow_identity("b", "", 20));
    // Touching "a" makes "b" the oldest.
    EXPECT_TRUE(limiter.allow_identity("a", "", 30));
    EXPECT_TRUE(limiter.allow_identity("c", "", 40));
    EXPECT_EQ(limiter.tracked_identities(), 2U);
    // "b" was evicted, so its tokens restart: a fresh bucket at full burst.
    EXPECT_TRUE(limiter.allow_identity("b", "", 40));
    EXPECT_EQ(limiter.tracked_identities(), 2U);
}

// The same recency rule the peer table follows, observed the same way: a survivor of an
// eviction is still holding the tokens it spent, a bucket that was dropped and asked for again
// starts full.
TEST(IdentityRateLimiterTest, TheBucketThatKeptCallingSurvives) {
    IdentityRateLimiter limiter(options_of(0.001, 1.0, 2));
    EXPECT_TRUE(limiter.allow_identity("a", "", 0));
    EXPECT_TRUE(limiter.allow_identity("b", "", 0));
    EXPECT_FALSE(limiter.allow_identity("a", "", 0));
    EXPECT_TRUE(limiter.allow_identity("c", "", 0));
    EXPECT_EQ(limiter.tracked_identities(), 2U);
    // "b" was the colder tenant, so "a" is still here and still out of tokens.
    EXPECT_FALSE(limiter.allow_identity("a", "", 0));
    EXPECT_TRUE(limiter.allow_identity("b", "", 0));
    EXPECT_EQ(limiter.tracked_identities(), 2U);
}

TEST(IdentityRateLimiterTest, LoweringTheCeilingDropsBucketsImmediately) {
    IdentityRateLimiter limiter(options_of(100.0, 100.0, 4));
    for (const std::string_view identity : {"a", "b", "c", "d"}) {
        EXPECT_TRUE(limiter.allow_identity(identity, "", 0));
    }
    EXPECT_EQ(limiter.tracked_identities(), 4U);
    limiter.set_max_keys(1);
    EXPECT_EQ(limiter.tracked_identities(), 1U);
    EXPECT_EQ(limiter.options().max_keys, 1U);
}

TEST(IdentityRateLimiterTest, InvalidKnobsAreIgnored) {
    IdentityRateLimiter limiter(options_of(1.0, 1.0, 2));
    limiter.set_rate_per_second(0.0);
    limiter.set_burst_capacity(0.5);
    limiter.set_max_keys(0);
    EXPECT_DOUBLE_EQ(limiter.options().rate_per_second, 1.0);
    EXPECT_DOUBLE_EQ(limiter.options().burst, 1.0);
    EXPECT_EQ(limiter.options().max_keys, 2U);
}

TEST(IdentityRateLimiterTest, PublishesEachShedExactlyOnce) {
    IdentityRateLimiter limiter(options_of(1.0, 1.0));
    tinyrpc::metrics::Registry registry;
    limiter.publish_metrics(registry);
    // Nothing shed yet, so nothing is published.
    EXPECT_TRUE(registry.render().empty());

    EXPECT_TRUE(limiter.allow_identity("a", "", 0));
    EXPECT_FALSE(limiter.allow_identity("a", "", 0));
    limiter.publish_metrics(registry);
    const std::string once = registry.render();
    EXPECT_NE(once.find("tinyrpc_rpc_identity_shed_total 1"), std::string::npos) << once;

    // A second scrape with no new refusals must not add anything: the registry takes
    // deltas and the limiter keeps the value it already published.
    limiter.publish_metrics(registry);
    EXPECT_EQ(registry.render(), once);
}

TEST(IdentityRateLimiterTest, TheInterceptorRefusesWithResourceExhausted) {
    auto limiter = std::make_shared<IdentityRateLimiter>(options_of(1.0, 1.0));
    const tinyrpc::rpc::Interceptor interceptor = make_identity_limit_interceptor(limiter);

    tinyrpc::codec::FrameMetadata metadata;
    CallContext first("svc", "method", metadata, tinyrpc::BufferView{});
    first.attributes[tinyrpc::rpc::kCallerIdentityAttribute] = "tenant";
    int calls = 0;
    const Expected<Buffer> admitted = interceptor(first, [&calls] {
        ++calls;
        return Buffer{};
    });
    ASSERT_TRUE(admitted.has_value());
    EXPECT_EQ(calls, 1);

    CallContext second("svc", "method", metadata, tinyrpc::BufferView{});
    second.attributes[tinyrpc::rpc::kCallerIdentityAttribute] = "tenant";
    const Expected<Buffer> refused = interceptor(second, [&calls] {
        ++calls;
        return Buffer{};
    });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    // The terminal never ran, so a refused call costs nothing beyond the check.
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(limiter->rejected_identities(), 1U);
}

TEST(IdentityRateLimiterTest, TheInterceptorChargesAPeerWhenNoIdentityWasResolved) {
    auto limiter = std::make_shared<IdentityRateLimiter>(options_of(1.0, 1.0));
    const tinyrpc::rpc::Interceptor interceptor = make_identity_limit_interceptor(limiter);

    tinyrpc::codec::FrameMetadata metadata;
    CallContext first("svc", "method", metadata, tinyrpc::BufferView{});
    first.peer = "192.168.4.17";
    EXPECT_TRUE(interceptor(first, [] { return Buffer{}; }).has_value());

    CallContext second("svc", "method", metadata, tinyrpc::BufferView{});
    second.peer = "192.168.4.99";
    // Same /24, so the aggregated peer bucket refuses the second call even though no
    // identity attribute was ever set.
    const Expected<Buffer> refused = interceptor(second, [] { return Buffer{}; });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
}

TEST(IdentityRateLimiterTest, AdoptsTheAdminValuesForEveryBucket) {
    auto limiter = std::make_shared<IdentityRateLimiter>(options_of(1.0, 1.0, 8));
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_identity_limiter(applier, limiter);

    const ConfigApplier::Result result =
        applier.apply(4, {{"rate_limiter.identity_rate_per_second", "10"},
                          {"rate_limiter.identity_burst", "3"},
                          {"rate_limiter.identity_max_keys", "2"}});
    EXPECT_EQ(result.adopted, 3U);
    EXPECT_TRUE(result.unadopted.empty());
    EXPECT_DOUBLE_EQ(limiter->options().rate_per_second, 10.0);
    EXPECT_DOUBLE_EQ(limiter->options().burst, 3.0);
    EXPECT_EQ(limiter->options().max_keys, 2U);
    // A tenant that starts now gets the new burst, which is the point of the knob.
    for (std::size_t index = 0; index < 3; ++index) {
        EXPECT_TRUE(limiter->allow_identity("tenant", "", 0));
    }
    EXPECT_FALSE(limiter->allow_identity("tenant", "", 0));
}

TEST(IdentityRateLimiterTest, IgnoresAnAdminValueItCannotParse) {
    auto limiter = std::make_shared<IdentityRateLimiter>(options_of(1.0, 1.0, 8));
    ConfigApplier applier;
    ::tinyrpc::governance::internal::attach_identity_limiter(applier, limiter);

    const ConfigApplier::Result result =
        applier.apply(5, {{"rate_limiter.identity_rate_per_second", "fast"},
                          {"rate_limiter.identity_burst", "0"},
                          {"rate_limiter.identity_max_keys", "many"}});
    EXPECT_EQ(result.adopted, 3U);
    EXPECT_DOUBLE_EQ(limiter->options().rate_per_second, 1.0);
    EXPECT_DOUBLE_EQ(limiter->options().burst, 1.0);
    EXPECT_EQ(limiter->options().max_keys, 8U);
}

TEST(IdentityRateLimiterTest, AChainShedsTheSecondTenantAndNotTheFirst) {
    auto limiter = std::make_shared<IdentityRateLimiter>(options_of(1.0, 1.0));
    tinyrpc::rpc::InterceptorChain chain;
    chain.add(make_identity_limit_interceptor(limiter));

    int served = 0;
    auto serve = [&served, &chain](std::string_view identity) {
        tinyrpc::codec::FrameMetadata metadata;
        CallContext context("svc", "method", metadata, tinyrpc::BufferView{});
        context.attributes[tinyrpc::rpc::kCallerIdentityAttribute] = identity;
        return chain.invoke(context, [&served] {
            ++served;
            return Expected<Buffer>(Buffer{});
        });
    };

    EXPECT_TRUE(serve("tenant-a").has_value());
    EXPECT_TRUE(serve("tenant-b").has_value());
    EXPECT_EQ(served, 2);
    const Expected<Buffer> refused = serve("tenant-a");
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(served, 2);
}

}  // namespace
