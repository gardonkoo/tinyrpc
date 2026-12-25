#include "tinyrpc/rpc/interceptor.hpp"

#include <gtest/gtest.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::AuditRecord;
using tinyrpc::rpc::AuthOptions;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::caller_identity_of;
using tinyrpc::rpc::ConcurrencyLimiter;
using tinyrpc::rpc::ConcurrencyLimitOptions;
using tinyrpc::rpc::Credential;
using tinyrpc::rpc::InterceptorChain;
using tinyrpc::rpc::make_audit_interceptor;
using tinyrpc::rpc::make_auth_interceptor;
using tinyrpc::rpc::make_limit_interceptor;
using tinyrpc::rpc::method_quota_key;
using tinyrpc::rpc::Next;
using tinyrpc::rpc::run_completion_hooks;

// The state one call would have: metadata a link may edit, and a request it may read.
// Declared in this order because the context holds a reference to the metadata.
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

AuthOptions one_credential() {
    AuthOptions options;
    options.credentials.push_back(Credential{"t-1", "svc-a"});
    return options;
}

// The outermost link runs first and the innermost last, and each one sees the answer on
// the way back: that pair is what an audit link depends on.
TEST(InterceptorChainTest, RunsLinksInTheOrderTheyWereAdded) {
    std::vector<int> order;
    InterceptorChain chain;
    chain.add([&order](CallContext&, const Next& next) {
        order.push_back(1);
        Expected<Buffer> outcome = next();
        order.push_back(4);
        return outcome;
    });
    chain.add([&order](CallContext&, const Next& next) {
        order.push_back(2);
        Expected<Buffer> outcome = next();
        order.push_back(3);
        return outcome;
    });
    EXPECT_EQ(chain.size(), 2U);

    Scope scope;
    const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "ok");
    EXPECT_EQ(order, (std::vector<int>{1, 2, 3, 4}));
}

// A link that answers without calling next is how a refusal costs nothing: the handler
// and every link inside it must not run.
TEST(InterceptorChainTest, StopsAtTheLinkThatAnswers) {
    InterceptorChain chain;
    chain.add(
        [](CallContext&, const Next&) { return Expected<Buffer>(ErrorCode::UNAUTHENTICATED); });
    bool inner_ran = false;
    chain.add([&inner_ran](CallContext&, const Next& next) {
        inner_ran = true;
        return next();
    });

    Scope scope;
    bool tail_ran = false;
    const auto outcome = chain.invoke(scope.context, [&tail_ran] {
        tail_ran = true;
        return answer("never");
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::UNAUTHENTICATED);
    EXPECT_FALSE(inner_ran);
    EXPECT_FALSE(tail_ran);
}

TEST(InterceptorChainTest, CallsTheTailDirectlyWhenEmpty) {
    InterceptorChain chain;
    EXPECT_TRUE(chain.empty());
    Scope scope;
    const auto outcome = chain.invoke(scope.context, [] { return answer("plain"); });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "plain");
}

// A tag added by one link is visible to the next one and to whatever frames the block:
// that is the whole mechanism a credential travels by.
TEST(InterceptorChainTest, ALinkCanAddATagTheRestOfTheChainSees) {
    InterceptorChain chain;
    chain.add([](CallContext& context, const Next& next) {
        context.metadata.auth_token = std::string("t-1");
        return next();
    });
    std::string seen;
    chain.add([&seen](CallContext& context, const Next& next) {
        seen = context.metadata.auth_token.value_or(std::string());
        return next();
    });

    Scope scope;
    ASSERT_TRUE(chain.invoke(scope.context, [] { return answer("ok"); }).has_value());
    EXPECT_EQ(seen, "t-1");
    EXPECT_EQ(scope.metadata.auth_token, "t-1");
}

TEST(InterceptorChainTest, CompletionHooksRunOnceAfterOutcome) {
    int hook_calls = 0;
    bool saw_value = false;
    std::string seen_body;
    ErrorCode seen_error = ErrorCode::OK;
    InterceptorChain chain;
    chain.add([&](CallContext& context, const Next& next) {
        context.on_complete([&](const Expected<Buffer>& outcome) {
            ++hook_calls;
            if (outcome) {
                saw_value = true;
                seen_body = outcome.value().to_string();
            } else {
                saw_value = false;
                seen_error = outcome.error();
            }
        });
        return next();
    });

    Scope scope;
    const auto succeeded = chain.invoke(scope.context, [] { return answer("ok"); });
    ASSERT_TRUE(succeeded.has_value());
    EXPECT_EQ(hook_calls, 1);
    EXPECT_TRUE(saw_value);
    EXPECT_EQ(seen_body, "ok");

    const auto failed =
        chain.invoke(scope.context, [] { return Expected<Buffer>(ErrorCode::OVERLOADED); });
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::OVERLOADED);
    EXPECT_EQ(hook_calls, 2);
    EXPECT_EQ(seen_error, ErrorCode::OVERLOADED);

    // A link exception still unwinds completion hooks with INTERNAL_ERROR.
    int exception_calls = 0;
    ErrorCode exception_outcome = ErrorCode::OK;
    InterceptorChain throwing_chain;
    throwing_chain.add([&](CallContext& context, const Next& next) {
        context.on_complete([&](const Expected<Buffer>& outcome) {
            ++exception_calls;
            exception_outcome = outcome ? ErrorCode::OK : outcome.error();
        });
        return next();
    });
    Scope throwing_scope;
    EXPECT_THROW((void)throwing_chain.invoke(
                     throwing_scope.context,
                     []() -> Expected<Buffer> { throw std::runtime_error("tail boom"); }),
                 std::runtime_error);
    EXPECT_EQ(exception_calls, 1);
    EXPECT_EQ(exception_outcome, ErrorCode::INTERNAL_ERROR);

    // Deferred mode leaves hooks for transfer and later terminal completion.
    int deferred_calls = 0;
    ErrorCode deferred_error = ErrorCode::OK;
    InterceptorChain deferred_chain;
    deferred_chain.add([&](CallContext& context, const Next& next) {
        context.on_complete([&](const Expected<Buffer>& outcome) {
            ++deferred_calls;
            deferred_error = outcome ? ErrorCode::OK : outcome.error();
        });
        return next();
    });
    Scope deferred_scope;
    const auto admission =
        deferred_chain.invoke_deferred(deferred_scope.context, [] { return answer("accepted"); });
    ASSERT_TRUE(admission.has_value());
    EXPECT_EQ(deferred_calls, 0);
    auto hooks = deferred_scope.context.take_completion_hooks();
    ASSERT_EQ(hooks.size(), 1U);
    run_completion_hooks(std::move(hooks), Expected<Buffer>(ErrorCode::DEADLINE_EXCEEDED));
    EXPECT_EQ(deferred_calls, 1);
    EXPECT_EQ(deferred_error, ErrorCode::DEADLINE_EXCEEDED);
    EXPECT_TRUE(deferred_scope.context.take_completion_hooks().empty());
}

TEST(InterceptorChainTest, CompletionHookExceptionDoesNotChangeOutcome) {
    bool second_hook_ran = false;
    bool second_saw_value = false;
    InterceptorChain chain;
    chain.add([&](CallContext& context, const Next& next) {
        context.on_complete([](const Expected<Buffer>&) { throw std::runtime_error("hook boom"); });
        context.on_complete([&](const Expected<Buffer>& outcome) {
            second_hook_ran = true;
            second_saw_value = outcome.has_value();
        });
        return next();
    });

    Scope scope;
    const auto outcome = chain.invoke(scope.context, [] { return answer("kept"); });
    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "kept");
    EXPECT_TRUE(second_hook_ran);
    EXPECT_TRUE(second_saw_value);

    second_hook_ran = false;
    second_saw_value = true;
    const auto failed =
        chain.invoke(scope.context, [] { return Expected<Buffer>(ErrorCode::OVERLOADED); });
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::OVERLOADED);
    EXPECT_TRUE(second_hook_ran);
    EXPECT_FALSE(second_saw_value);
}

TEST(InterceptorAuthTest, NamesTheCallerOfAKnownCredential) {
    InterceptorChain chain;
    chain.add(make_auth_interceptor(one_credential()));

    Scope scope;
    scope.metadata.auth_token = std::string("t-1");
    ASSERT_TRUE(chain.invoke(scope.context, [] { return answer("ok"); }).has_value());
    EXPECT_EQ(caller_identity_of(scope.context), "svc-a");
}

TEST(InterceptorAuthTest, RefusesAnUnknownOrMissingCredential) {
    InterceptorChain chain;
    chain.add(make_auth_interceptor(one_credential()));

    Scope unknown;
    unknown.metadata.auth_token = std::string("t-2");
    const auto refused = chain.invoke(unknown.context, [] { return answer("ok"); });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::UNAUTHENTICATED);
    EXPECT_EQ(caller_identity_of(unknown.context), "");

    Scope missing;
    const auto absent = chain.invoke(missing.context, [] { return answer("ok"); });
    ASSERT_FALSE(absent.has_value());
    EXPECT_EQ(absent.error(), ErrorCode::UNAUTHENTICATED);
}

// The rollout case: a server that is not ready to require a credential still resolves
// one when it is offered, so an audit line has a name for the callers that send one.
TEST(InterceptorAuthTest, LetsAnAnonymousCallThroughWhenNotRequired) {
    AuthOptions options = one_credential();
    options.required = false;
    InterceptorChain chain;
    chain.add(make_auth_interceptor(std::move(options)));

    Scope anonymous;
    ASSERT_TRUE(chain.invoke(anonymous.context, [] { return answer("ok"); }).has_value());
    EXPECT_EQ(caller_identity_of(anonymous.context), "");

    Scope known;
    known.metadata.auth_token = std::string("t-1");
    ASSERT_TRUE(chain.invoke(known.context, [] { return answer("ok"); }).has_value());
    EXPECT_EQ(caller_identity_of(known.context), "svc-a");
}

// The record has to name the outcome the caller received, which for a refusal further
// down the chain is that refusal and not OK.
TEST(InterceptorAuditTest, RecordsTheOutcomeAndTheCaller) {
    std::vector<AuditRecord> records;
    InterceptorChain chain;
    chain.add(make_auth_interceptor(one_credential()));
    chain.add(make_audit_interceptor(
        [&records](const AuditRecord& record) { records.push_back(record); }));

    Scope scope;
    scope.metadata.auth_token = std::string("t-1");
    scope.context.connection_id = 9;
    scope.context.request_id = 77;
    const auto failed =
        chain.invoke(scope.context, [] { return Expected<Buffer>(ErrorCode::OVERLOADED); });
    ASSERT_FALSE(failed.has_value());
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].service, "Echo");
    EXPECT_EQ(records[0].method, "Echo");
    EXPECT_EQ(records[0].caller, "svc-a");
    EXPECT_EQ(records[0].connection_id, 9U);
    EXPECT_EQ(records[0].request_id, 77U);
    EXPECT_EQ(records[0].outcome, ErrorCode::OVERLOADED);

    const auto served = chain.invoke(scope.context, [] { return answer("ok"); });
    ASSERT_TRUE(served.has_value());
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[1].outcome, ErrorCode::OK);
}

// Capacity is per method, and a refusal must not consume any of it: a limiter that
// leaked a slot on the refused path would ratchet itself shut.
TEST(InterceptorLimitTest, RefusesAboveTheCapAndReturnsTheSlot) {
    auto limiter = std::make_shared<ConcurrencyLimiter>(1);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(limiter));

    Scope scope;
    bool ran = false;
    const auto outer = chain.invoke(scope.context, [&] {
        ran = true;
        EXPECT_EQ(limiter->in_flight("Echo/Echo"), 1U);
        // A second call to the same method while the first is still inside the chain.
        const auto inner = chain.invoke(scope.context, [] { return answer("inner"); });
        EXPECT_FALSE(inner.has_value());
        EXPECT_EQ(inner.error(), ErrorCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(limiter->in_flight("Echo/Echo"), 1U);
        return answer("outer");
    });
    ASSERT_TRUE(outer.has_value());
    EXPECT_TRUE(ran);
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 0U);

    // The other method was never touched by the refusal.
    EXPECT_EQ(limiter->in_flight("Echo/Other"), 0U);
}

TEST(InterceptorLimitTest, RefusesEverythingWhenTheCapacityIsZero) {
    InterceptorChain chain;
    chain.add(make_limit_interceptor(std::make_shared<ConcurrencyLimiter>(0)));

    Scope scope;
    bool tail_ran = false;
    const auto outcome = chain.invoke(scope.context, [&tail_ran] {
        tail_ran = true;
        return answer("never");
    });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_FALSE(tail_ran);
}

TEST(InterceptorLimitTest, CompletionHookHoldsSlotUntilOutcome) {
    auto limiter = std::make_shared<ConcurrencyLimiter>(1);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(limiter));

    Scope first;
    bool tail_ran = false;
    const auto admitted = chain.invoke_deferred(first.context, [&tail_ran] {
        tail_ran = true;
        return answer("ok");
    });
    ASSERT_TRUE(admitted.has_value());
    EXPECT_TRUE(tail_ran);
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 1U);

    Scope second;
    const auto refused = chain.invoke_deferred(second.context, [] { return answer("later"); });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 1U);

    first.context.run_completion(admitted);
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 0U);

    Scope third;
    const auto third_admitted =
        chain.invoke_deferred(third.context, [] { return answer("third"); });
    ASSERT_TRUE(third_admitted.has_value());
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 1U);
    third.context.run_completion(third_admitted);
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 0U);

    // A later sync call still releases its slot on return rather than waiting for a hook.
    Scope sync;
    const auto served = chain.invoke(sync.context, [] { return answer("sync"); });
    ASSERT_TRUE(served.has_value());
    EXPECT_EQ(limiter->in_flight("Echo/Echo"), 0U);
}

// The table is what makes the quota per method rather than per process: a method named in it is
// held to its own number while everything else falls back to the default.
TEST(InterceptorLimitTest, AListedMethodGetsItsOwnBoundAndTheRestUseTheDefault) {
    ConcurrencyLimitOptions options;
    options.default_limit = 3;
    options.limits.emplace(method_quota_key("Echo", "Echo"), 1);
    auto limiter = std::make_shared<ConcurrencyLimiter>(options);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(limiter));

    const std::string listed = method_quota_key("Echo", "Echo");
    const std::string unlisted = method_quota_key("Echo", "Other");
    EXPECT_EQ(limiter->limit_for(listed), 1U);
    EXPECT_EQ(limiter->limit_for(unlisted), 3U);

    // One call to the listed method fills it, and its second call is refused.
    Scope held;
    const auto admitted = chain.invoke_deferred(held.context, [] { return answer("held"); });
    ASSERT_TRUE(admitted.has_value());
    EXPECT_EQ(limiter->in_flight(listed), 1U);

    Scope again;
    const auto refused = chain.invoke(again.context, [] { return answer("second"); });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);

    // The other method still answers on the default bound while the listed one is full: this is
    // the pair of facts that makes the quota per method.
    tinyrpc::codec::FrameMetadata other_metadata;
    Buffer other_request;
    CallContext other_context{"Echo", "Other", other_metadata, other_request.view()};
    const auto elsewhere = chain.invoke(other_context, [] { return answer("elsewhere"); });
    ASSERT_TRUE(elsewhere.has_value());
    EXPECT_EQ(limiter->in_flight(unlisted), 0U);

    held.context.run_completion(admitted);
    EXPECT_EQ(limiter->in_flight(listed), 0U);
    EXPECT_EQ(limiter->in_flight(unlisted), 0U);
}

// A zero override closes one method and leaves the rest alone: the shape an operator takes one
// path out of service with, and the reason zero keeps meaning refuse rather than unlimited.
TEST(InterceptorLimitTest, AZeroOverrideClosesOneMethodOnly) {
    ConcurrencyLimitOptions options;
    options.default_limit = 8;
    options.limits.emplace(method_quota_key("Echo", "Off"), 0);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(std::make_shared<ConcurrencyLimiter>(options)));

    tinyrpc::codec::FrameMetadata closed_metadata;
    Buffer closed_request;
    CallContext closed{"Echo", "Off", closed_metadata, closed_request.view()};
    const auto refused = chain.invoke(closed, [] { return answer("off"); });
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);

    Scope open;
    const auto served = chain.invoke(open.context, [] { return answer("on"); });
    ASSERT_TRUE(served.has_value());
}

// A live change lands between calls: raising a bound admits the next call, and lowering one
// leaves what is already running alone.
TEST(InterceptorLimitTest, ABoundChangeTakesEffectOnTheNextCall) {
    ConcurrencyLimitOptions options;
    options.default_limit = 1;
    auto limiter = std::make_shared<ConcurrencyLimiter>(options);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(limiter));

    Scope held;
    const auto admitted = chain.invoke_deferred(held.context, [] { return answer("held"); });
    ASSERT_TRUE(admitted.has_value());

    Scope refused_scope;
    ASSERT_FALSE(chain.invoke(refused_scope.context, [] { return answer("no"); }).has_value());

    limiter->set_default_limit(2);
    Scope raised;
    ASSERT_TRUE(chain.invoke(raised.context, [] { return answer("yes"); }).has_value());

    // Lowering back does not evict the call already inside.
    limiter->set_default_limit(1);
    EXPECT_EQ(limiter->in_flight(method_quota_key("Echo", "Echo")), 1U);
    held.context.run_completion(admitted);
    EXPECT_EQ(limiter->in_flight(method_quota_key("Echo", "Echo")), 0U);
}

// A refusal is attributable: the scrape names the method it turned away, and a second scrape
// with no new refusals adds nothing.
TEST(InterceptorLimitTest, PublishNamesTheMethodThatWasRefused) {
    ConcurrencyLimitOptions options;
    options.default_limit = 1;
    auto limiter = std::make_shared<ConcurrencyLimiter>(options);
    InterceptorChain chain;
    chain.add(make_limit_interceptor(limiter));

    tinyrpc::metrics::Registry registry;
    limiter->publish_metrics(registry);
    EXPECT_TRUE(registry.render().empty()) << "nothing refused yet, so nothing to report";

    Scope held;
    const auto admitted = chain.invoke_deferred(held.context, [] { return answer("held"); });
    ASSERT_TRUE(admitted.has_value());
    for (int attempt = 0; attempt < 2; ++attempt) {
        Scope refused;
        ASSERT_FALSE(chain.invoke(refused.context, [] { return answer("no"); }).has_value());
    }

    limiter->publish_metrics(registry);
    const std::string once = registry.render();
    EXPECT_NE(once.find("tinyrpc_rpc_method_quota_shed_total{method=\"Echo/Echo\"} 2"),
              std::string::npos)
        << once;

    limiter->publish_metrics(registry);
    EXPECT_EQ(registry.render(), once);

    held.context.run_completion(admitted);
}

}  // namespace
