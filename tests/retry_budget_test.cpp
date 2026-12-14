#include "tinyrpc/rpc/retry.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::InterceptorChain;
using tinyrpc::rpc::make_retry_interceptor;
using tinyrpc::rpc::RetryBudget;
using tinyrpc::rpc::RetryBudgetPolicy;
using tinyrpc::rpc::RetryHooks;
using tinyrpc::rpc::RetryPolicy;

RetryBudgetPolicy small_bucket() {
    RetryBudgetPolicy policy;
    policy.max_tokens = 4;
    policy.token_ratio_percent = 50;
    policy.floor_percent = 50;
    return policy;
}

// The state one call has in a channel: the metadata a link may edit and the request it may
// read, in this order because the context holds a reference.
struct Scope {
    tinyrpc::codec::FrameMetadata metadata;
    Buffer request;
    CallContext context{"Echo", "Echo", metadata, request.view()};
};

// A key of the length the wire format allows. Assigning a string rather than a literal keeps
// GCC from reading the optional's previous value as possibly uninitialised at -O3.
std::string key_of(std::size_t size, char fill) {
    return std::string(size, fill);
}

RetryPolicy three_attempts() {
    RetryPolicy policy;
    policy.max_attempts = 3;
    policy.initial_backoff = std::chrono::milliseconds(10);
    policy.max_backoff = std::chrono::milliseconds(50);
    policy.multiplier = 2;
    return policy;
}

RetryHooks instant_hooks() {
    RetryHooks hooks;
    hooks.backoff = [](std::chrono::milliseconds ceiling) { return ceiling; };
    hooks.sleep = [](std::chrono::milliseconds /*wait*/) {};
    return hooks;
}

TEST(RetryBudgetTest, StartsFullAndStopsAtTheReserve) {
    RetryBudget budget(small_bucket());
    EXPECT_EQ(budget.available_tokens(), 4U);
    // Four tokens, half of them reserved: two retries are allowed, the third is refused.
    EXPECT_TRUE(budget.try_acquire());
    EXPECT_TRUE(budget.try_acquire());
    EXPECT_FALSE(budget.try_acquire());
    EXPECT_EQ(budget.available_tokens(), 2U);
}

TEST(RetryBudgetTest, ASuccessEarnsAFractionOfAToken) {
    RetryBudget budget(small_bucket());
    ASSERT_TRUE(budget.try_acquire());
    ASSERT_TRUE(budget.try_acquire());
    ASSERT_FALSE(budget.try_acquire());
    budget.record_success();
    // One success pays for half a retry, so the balance is above the reserve again.
    EXPECT_TRUE(budget.try_acquire());
    EXPECT_FALSE(budget.try_acquire());
}

TEST(RetryBudgetTest, ASuccessCannotExceedTheCeiling) {
    RetryBudget budget(small_bucket());
    for (int index = 0; index < 20; ++index) {
        budget.record_success();
    }
    EXPECT_EQ(budget.available_tokens(), 4U);
}

TEST(RetryBudgetTest, AZeroRatioEarnsNothing) {
    RetryBudgetPolicy policy = small_bucket();
    policy.token_ratio_percent = 0;
    RetryBudget budget(policy);
    budget.record_success();
    EXPECT_EQ(budget.available_tokens(), 4U);
}

TEST(RetryBudgetTest, AFullReserveFloorAllowsNoRetry) {
    RetryBudgetPolicy policy = small_bucket();
    policy.floor_percent = 100;
    RetryBudget budget(policy);
    EXPECT_FALSE(budget.try_acquire());
    budget.reset();
    EXPECT_EQ(budget.available_tokens(), 4U);
    EXPECT_FALSE(budget.try_acquire());
}

TEST(RetryBudgetTest, TheDefaultBucketSurvivesFiftyRetries) {
    RetryBudget budget;
    std::uint32_t granted = 0;
    for (int index = 0; index < static_cast<int>(tinyrpc::RETRY_BUDGET_MAX_TOKENS) * 2; ++index) {
        if (budget.try_acquire()) {
            ++granted;
        }
    }
    EXPECT_EQ(granted, tinyrpc::RETRY_BUDGET_MAX_TOKENS *
                           (100U - tinyrpc::RETRY_BUDGET_FLOOR_PERCENT) / 100U);
}

TEST(RetryBudgetTest, ExhaustionStopsTheInterceptorFromRepeating) {
    RetryBudgetPolicy policy;
    policy.max_tokens = 2;
    policy.token_ratio_percent = 0;
    policy.floor_percent = 0;
    auto budget = std::make_shared<RetryBudget>(policy);

    // The policy alone would allow five attempts; two tokens buy two retries, so the budget
    // is what ends the call at three.
    RetryPolicy retry = three_attempts();
    retry.max_attempts = 5;

    InterceptorChain chain;
    chain.add(make_retry_interceptor(retry, instant_hooks(), budget));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::CONNECTION_CLOSED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(attempts, 3);
    EXPECT_EQ(budget->available_tokens(), 0U);
}

TEST(RetryBudgetTest, ASuccessfulCallRefillsTheBudget) {
    RetryBudgetPolicy policy;
    policy.max_tokens = 1;
    policy.token_ratio_percent = 100;
    policy.floor_percent = 0;
    auto budget = std::make_shared<RetryBudget>(policy);
    // Spend the single token first, so the refill below is the only way back to one.
    ASSERT_TRUE(budget->try_acquire());
    ASSERT_EQ(budget->available_tokens(), 0U);

    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), instant_hooks(), budget));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    const auto outcome = chain.invoke(scope.context, [] {
        Buffer response;
        response.append(std::string_view("served"));
        return Expected<Buffer>(std::move(response));
    });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(budget->available_tokens(), 1U);
}

}  // namespace