#include "tinyrpc/rpc/idempotency.hpp"
#include "tinyrpc/rpc/retry.hpp"

#include <gtest/gtest.h>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::IdempotencyStore;
using tinyrpc::rpc::InterceptorChain;
using tinyrpc::rpc::kAttemptAttribute;
using tinyrpc::rpc::kReplayedAttribute;
using tinyrpc::rpc::make_idempotency_interceptor;
using tinyrpc::rpc::make_idempotent_marker;
using tinyrpc::rpc::make_retry_interceptor;
using tinyrpc::rpc::Next;
using tinyrpc::rpc::RetryHooks;
using tinyrpc::rpc::RetryPolicy;
using tinyrpc::rpc::WaitMode;

// The state one call would have in a channel or a server: the metadata a link may edit and
// the request it may read, in this order because the context holds a reference.
struct Scope {
    tinyrpc::codec::FrameMetadata metadata;
    Buffer request;
    CallContext context{"Echo", "Echo", metadata, request.view()};
};

Expected<Buffer> answer(std::string_view text) {
    Buffer response;
    response.append(text);
    return response;
}

std::string key_of(std::size_t size, char fill) {
    return std::string(size, fill);
}

// Deterministic hooks: the schedule a test asserts is the ceiling itself, so nothing is
// random and nothing sleeps.
struct ScriptedRetry {
    std::vector<std::chrono::milliseconds> waits;

    RetryHooks hooks() {
        RetryHooks made;
        made.backoff = [](std::chrono::milliseconds ceiling) { return ceiling; };
        made.sleep = [this](std::chrono::milliseconds wait) { waits.push_back(wait); };
        return made;
    }
};

RetryPolicy three_attempts() {
    RetryPolicy policy;
    policy.max_attempts = 3;
    policy.initial_backoff = std::chrono::milliseconds(50);
    policy.max_backoff = std::chrono::milliseconds(500);
    policy.multiplier = 2;
    return policy;
}

TEST(RetryTest, RepeatsARetryableFailureUntilItSucceeds) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        if (attempts < 3) {
            return Expected<Buffer>(ErrorCode::OVERLOADED);
        }
        return answer("served");
    });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "served");
    EXPECT_EQ(attempts, 3);
    ASSERT_EQ(scripted.waits.size(), 2U);
    EXPECT_EQ(scripted.waits[0], std::chrono::milliseconds(50));
    EXPECT_EQ(scripted.waits[1], std::chrono::milliseconds(100));
    EXPECT_EQ(scope.context.attributes[kAttemptAttribute], "3");
}

TEST(RetryTest, StopsAtTheAttemptLimit) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::OVERLOADED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::OVERLOADED);
    EXPECT_EQ(attempts, 3);
    EXPECT_EQ(scripted.waits.size(), 2U);
}

// The rule that keeps one failure from becoming two effects: a call that did not say it
// is safe to repeat is run once, however retryable its failure looks.
TEST(RetryTest, DoesNotRepeatACallThatDidNotDeclareItselfRepeatable) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::CONNECTION_CLOSED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(attempts, 1);
    EXPECT_TRUE(scripted.waits.empty());
}

TEST(RetryTest, DoesNotRepeatAnErrorARepeatCannotFix) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::INVALID_ARGUMENT);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(attempts, 1);
    EXPECT_TRUE(scripted.waits.empty());
}

TEST(RetryTest, CapsTheBackoffAtTheCeiling) {
    ScriptedRetry scripted;
    RetryPolicy policy = three_attempts();
    policy.initial_backoff = std::chrono::milliseconds(400);
    policy.max_backoff = std::chrono::milliseconds(500);
    policy.multiplier = 4;

    InterceptorChain chain;
    chain.add(make_retry_interceptor(policy, scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    (void)chain.invoke(scope.context, [] { return Expected<Buffer>(ErrorCode::OVERLOADED); });
    ASSERT_EQ(scripted.waits.size(), 2U);
    EXPECT_EQ(scripted.waits[0], std::chrono::milliseconds(400));
    EXPECT_EQ(scripted.waits[1], std::chrono::milliseconds(500));
}

// A link installed where the thread is shared with other work may not park it. Without a
// wait the repeats leave back to back, which the attempt limit and the budget still bound.
TEST(RetryTest, RunsWithoutWaitingWhenThePolicyForbidsSleeping) {
    ScriptedRetry scripted;
    RetryPolicy policy = three_attempts();
    policy.wait = WaitMode::none;

    InterceptorChain chain;
    chain.add(make_retry_interceptor(policy, scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::OVERLOADED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::OVERLOADED);
    EXPECT_EQ(attempts, 3);
    EXPECT_TRUE(scripted.waits.empty());
}

// The same rule decided by the thread rather than by the policy: the reactor marks itself
// while it dispatches, and a retry link that finds itself there does not sleep.
TEST(RetryTest, DoesNotParkAThreadThatPromisedNotToBlock) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));
    const ::tinyrpc::util::internal::BlockingForbiddenScope no_blocking;

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::OVERLOADED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(attempts, 3);
    EXPECT_TRUE(scripted.waits.empty());
}

// A pause that does not fit before the caller's deadline is not waited out: the call has
// spent its budget, and delaying the error past it only hands the caller a later one.
TEST(RetryTest, DoesNotWaitPastTheCallersDeadline) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    // The first backoff is 50 ms, so a deadline 10 ms out leaves no room for one repeat.
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    scope.metadata.deadline_unix_ms = static_cast<std::uint64_t>(now) + 10;

    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::OVERLOADED);
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::OVERLOADED);
    EXPECT_EQ(attempts, 1);
    EXPECT_TRUE(scripted.waits.empty());
}

// The other end of the same rule: a deadline with room left is not an excuse to stop
// retrying, and the schedule is the one the policy asked for.
TEST(RetryTest, WaitsWhileTheDeadlineStillHasRoom) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    scope.metadata.deadline_unix_ms = static_cast<std::uint64_t>(now) + 5000;

    int attempts = 0;
    (void)chain.invoke(scope.context, [&attempts] {
        ++attempts;
        return Expected<Buffer>(ErrorCode::OVERLOADED);
    });
    EXPECT_EQ(attempts, 3);
    ASSERT_EQ(scripted.waits.size(), 2U);
    EXPECT_EQ(scripted.waits[0], std::chrono::milliseconds(50));
    EXPECT_EQ(scripted.waits[1], std::chrono::milliseconds(100));
}

// A read-only call has no key because it needs none: the marker says the same thing, and
// has to be outside the retry link to be seen before the first attempt.
TEST(RetryTest, RepeatsACallTheMarkerDeclaredRepeatable) {
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_idempotent_marker());
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));

    Scope scope;
    int attempts = 0;
    const auto outcome = chain.invoke(scope.context, [&attempts] {
        ++attempts;
        if (attempts == 1) {
            return Expected<Buffer>(ErrorCode::CONNECTION_TIMEOUT);
        }
        return answer("second");
    });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "second");
    EXPECT_EQ(attempts, 2);
}

TEST(RetryTest, LeavesDeadlineExceededAlone) {
    RetryPolicy policy = three_attempts();
    EXPECT_FALSE(tinyrpc::rpc::is_retryable(ErrorCode::DEADLINE_EXCEEDED));
    EXPECT_FALSE(tinyrpc::rpc::is_retryable(ErrorCode::UNAUTHENTICATED));
    EXPECT_TRUE(tinyrpc::rpc::is_retryable(ErrorCode::OVERLOADED));
    EXPECT_TRUE(tinyrpc::rpc::is_retryable(ErrorCode::RESOURCE_EXHAUSTED));
    EXPECT_TRUE(tinyrpc::rpc::is_retryable(ErrorCode::CONNECTION_CLOSED));
    EXPECT_TRUE(tinyrpc::rpc::is_retryable(ErrorCode::CONNECTION_TIMEOUT));
    EXPECT_EQ(policy.max_attempts, 3U);
}

TEST(IdempotencyStoreTest, RemembersASuccessAndReplaysIt) {
    IdempotencyStore store;
    EXPECT_FALSE(store.lookup("Echo/Echo#k").has_value());

    store.remember("Echo/Echo#k", answer("first"));
    // One projection instead of two layers of emptiness: the store answers with an
    // answer, and a missing entry becomes an error the assertion below can name.
    const Expected<Buffer> stored =
        store.lookup("Echo/Echo#k").value_or(Expected<Buffer>(ErrorCode::NOT_FOUND));
    ASSERT_TRUE(stored.has_value());
    EXPECT_EQ(stored.value().to_string(), "first");
    EXPECT_EQ(store.size(), 1U);
}

// A stored failure would make a transient error permanent for the life of the entry.
TEST(IdempotencyStoreTest, DoesNotRememberAFailure) {
    IdempotencyStore store;
    store.remember("Echo/Echo#k", Expected<Buffer>(ErrorCode::OVERLOADED));
    EXPECT_FALSE(store.lookup("Echo/Echo#k").has_value());
    EXPECT_EQ(store.size(), 0U);
}

TEST(IdempotencyStoreTest, ForgetsAnAnswerAfterTheTtl) {
    auto now =
        std::make_shared<IdempotencyStore::Clock::time_point>(IdempotencyStore::Clock::now());
    IdempotencyStore::Options options;
    options.ttl = std::chrono::milliseconds(1000);
    options.now = [now] { return *now; };
    IdempotencyStore store(options);

    store.remember("Echo/Echo#k", answer("first"));
    *now += std::chrono::milliseconds(999);
    EXPECT_TRUE(store.lookup("Echo/Echo#k").has_value());

    *now += std::chrono::milliseconds(2);
    EXPECT_FALSE(store.lookup("Echo/Echo#k").has_value());
    EXPECT_EQ(store.size(), 0U);
}

// A replay hits the same key again, so recency and not insertion order decides who leaves.
TEST(IdempotencyStoreTest, EvictsTheLeastRecentlyUsedKey) {
    IdempotencyStore::Options options;
    options.capacity = 2;
    IdempotencyStore store(options);

    store.remember("a", answer("a"));
    store.remember("b", answer("b"));
    ASSERT_TRUE(store.lookup("a").has_value());
    store.remember("c", answer("c"));

    EXPECT_EQ(store.size(), 2U);
    EXPECT_TRUE(store.lookup("a").has_value());
    EXPECT_FALSE(store.lookup("b").has_value());
    EXPECT_TRUE(store.lookup("c").has_value());
}

TEST(IdempotencyStoreTest, TreatsZeroCapacityAsOneEntry) {
    IdempotencyStore::Options options;
    options.capacity = 0;
    IdempotencyStore store(options);

    store.remember("a", answer("a"));
    store.remember("b", answer("b"));
    EXPECT_EQ(store.size(), 1U);
    EXPECT_FALSE(store.lookup("a").has_value());
    EXPECT_TRUE(store.lookup("b").has_value());
}

TEST(IdempotencyLinkTest, ReplaysTheFirstAnswerInsteadOfRunningTheHandler) {
    auto store = std::make_shared<IdempotencyStore>();
    InterceptorChain chain;
    chain.add(make_idempotency_interceptor(store));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int runs = 0;
    const auto first = chain.invoke(scope.context, [&runs] {
        ++runs;
        return answer("first");
    });
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first.value().to_string(), "first");
    EXPECT_EQ(runs, 1);
    EXPECT_EQ(scope.context.attributes.count(kReplayedAttribute), 0U);

    const auto replay = chain.invoke(scope.context, [&runs] {
        ++runs;
        return answer("second");
    });
    ASSERT_TRUE(replay.has_value());
    EXPECT_EQ(replay.value().to_string(), "first");
    EXPECT_EQ(runs, 1);
    EXPECT_EQ(scope.context.attributes[kReplayedAttribute], "1");
}

TEST(IdempotencyLinkTest, RunsTheHandlerForEveryCallWithoutAKey) {
    auto store = std::make_shared<IdempotencyStore>();
    InterceptorChain chain;
    chain.add(make_idempotency_interceptor(store));

    Scope scope;
    int runs = 0;
    for (int call = 0; call < 2; ++call) {
        const auto outcome = chain.invoke(scope.context, [&runs] {
            ++runs;
            return answer("answer");
        });
        ASSERT_TRUE(outcome.has_value());
    }
    EXPECT_EQ(runs, 2);
    EXPECT_EQ(store->size(), 0U);
}

// A failure is not replayed, so the retry link that sits outside can actually retry: this
// is the pair the two links are meant to form.
TEST(IdempotencyLinkTest, LetsARetryRunTheHandlerAgain) {
    auto store = std::make_shared<IdempotencyStore>();
    ScriptedRetry scripted;
    InterceptorChain chain;
    chain.add(make_retry_interceptor(three_attempts(), scripted.hooks()));
    chain.add(make_idempotency_interceptor(store));

    Scope scope;
    scope.metadata.idempotency_key = key_of(16, 'k');
    int runs = 0;
    const auto outcome = chain.invoke(scope.context, [&runs] {
        ++runs;
        if (runs == 1) {
            return Expected<Buffer>(ErrorCode::OVERLOADED);
        }
        return answer("served");
    });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "served");
    EXPECT_EQ(runs, 2);
    EXPECT_EQ(store->size(), 1U);
}

}  // namespace
