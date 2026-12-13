// Authorisation: the table that says which method needs which scope, the grants that say
// who holds one, and the link that joins them. The auth link answers "who"; this one
// answers "may", and the pair is only useful together.
#include "tinyrpc/rpc/authorization.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::AuditRecord;
using tinyrpc::rpc::AuthOptions;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::Credential;
using tinyrpc::rpc::InterceptorChain;
using tinyrpc::rpc::make_audit_interceptor;
using tinyrpc::rpc::make_auth_interceptor;
using tinyrpc::rpc::make_authorization_interceptor;
using tinyrpc::rpc::Next;
using tinyrpc::rpc::ScopeGrants;
using tinyrpc::rpc::ScopePolicy;

// The call a link sees: metadata it may read, and a context that references it. Declared
// in this order because the context holds a reference to the metadata.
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

std::shared_ptr<ScopePolicy> policy_of(std::vector<std::pair<std::string, std::string>> rules) {
    auto policy = std::make_shared<ScopePolicy>();
    for (auto& [pattern, scope] : rules) {
        policy->require(pattern, scope);
    }
    return policy;
}

// The most specific rule wins: a service level rule exists to make an exception to a
// global one, so it must not be overridden by it.
TEST(ScopePolicyTest, PrefersTheMostSpecificRule) {
    const auto policy = policy_of({{"*", "read"}, {"Echo.*", "write"}, {"Echo.Delete", "admin"}});
    EXPECT_EQ(policy->required_scope("Echo", "Delete"), "admin");
    EXPECT_EQ(policy->required_scope("Echo", "Say"), "write");
    EXPECT_EQ(policy->required_scope("Admin", "Reload"), "read");
}

TEST(ScopePolicyTest, SaysNothingForAMethodNoRuleCovers) {
    const auto policy = policy_of({{"Echo.Say", "write"}});
    EXPECT_EQ(policy->required_scope("Echo", "Delete"), "");
    EXPECT_EQ(policy->rule_count(), 1U);
}

// An empty scope removes the rule, which is how a method is opened again after a rule
// covered it; leaving that out would make the table append-only in practice.
TEST(ScopePolicyTest, AnEmptyScopeRemovesTheRule) {
    auto policy = std::make_shared<ScopePolicy>();
    policy->require("Echo.Say", "write");
    policy->require("Echo.Say", "");
    EXPECT_EQ(policy->required_scope("Echo", "Say"), "");
    EXPECT_EQ(policy->rule_count(), 0U);
}

TEST(ScopeGrantsTest, HoldsWhatItWasGivenAndNothingElse) {
    ScopeGrants grants;
    grants.grant("svc-a", "write");
    EXPECT_TRUE(grants.allows("svc-a", "write"));
    EXPECT_FALSE(grants.allows("svc-a", "admin"));
    EXPECT_FALSE(grants.allows("svc-b", "write"));
}

TEST(ScopeGrantsTest, AStarScopeIsAnAdministrator) {
    ScopeGrants grants;
    grants.grant("ops", "*");
    EXPECT_TRUE(grants.allows("ops", "admin"));
    EXPECT_TRUE(grants.allows("ops", "anything-at-all"));
}

// No identity means no answer to "may", so the link refuses instead of treating an
// anonymous call as trusted. This is the failure an operator sees immediately when the
// auth link is missing, rather than the one they never notice.
TEST(AuthorizationInterceptorTest, RefusesACallerWithNoIdentity) {
    const auto policy = policy_of({{"*", "read"}});
    const auto grants = std::make_shared<ScopeGrants>();
    grants->grant("svc-a", "read");
    InterceptorChain chain;
    chain.add(make_authorization_interceptor(policy, grants));

    Scope scope;
    const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::PERMISSION_DENIED);
}

// The whole point of the pair: auth resolves an identity, authorisation decides, and a
// caller whose token is real but whose grants are short is refused with the identity still
// on the call for the audit link to name.
TEST(AuthorizationInterceptorTest, RefusesATokenWithoutTheScopeAndAuditsWhoItWas) {
    const auto policy = policy_of({{"Echo.Delete", "admin"}});
    const auto grants = std::make_shared<ScopeGrants>();
    grants->grant("svc-a", "write");

    AuthOptions options;
    options.credentials.push_back(Credential{"t-1", "svc-a"});

    std::vector<AuditRecord> records;
    InterceptorChain chain;
    // Audit outermost so it sees the refusal, then auth, then authorisation, then capacity:
    // a refusal at this depth costs no worker and no queue slot.
    chain.add(make_audit_interceptor(
        [&records](const AuditRecord& record) { records.push_back(record); }));
    chain.add(make_auth_interceptor(options));
    chain.add(make_authorization_interceptor(policy, grants));

    Scope scope;
    scope.context.method = "Delete";
    scope.metadata.auth_token = std::string("t-1");
    const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });

    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error(), ErrorCode::PERMISSION_DENIED);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].caller, "svc-a");
    EXPECT_EQ(records[0].scope, "admin");
    EXPECT_EQ(records[0].outcome, ErrorCode::PERMISSION_DENIED);
}

TEST(AuthorizationInterceptorTest, LetsAGrantedCallThroughAndRecordsTheScope) {
    const auto policy = policy_of({{"Echo.*", "write"}});
    const auto grants = std::make_shared<ScopeGrants>();
    grants->grant("svc-a", "write");

    AuthOptions options;
    options.credentials.push_back(Credential{"t-1", "svc-a"});

    std::vector<AuditRecord> records;
    InterceptorChain chain;
    chain.add(make_audit_interceptor(
        [&records](const AuditRecord& record) { records.push_back(record); }));
    chain.add(make_auth_interceptor(options));
    chain.add(make_authorization_interceptor(policy, grants));

    Scope scope;
    scope.context.method = "Say";
    scope.metadata.auth_token = std::string("t-1");
    const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });

    ASSERT_TRUE(outcome.has_value());
    EXPECT_EQ(outcome.value().to_string(), "ok");
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].caller, "svc-a");
    EXPECT_EQ(records[0].scope, "write");
    EXPECT_EQ(records[0].outcome, ErrorCode::OK);
}

// A method no rule covers is open, and an audit line must not claim a decision nobody
// made: the scope field stays empty rather than naming an invented one.
TEST(AuthorizationInterceptorTest, AnUnruledMethodRunsWithoutAScopeOnTheRecord) {
    const auto policy = policy_of({{"Echo.Say", "write"}});
    const auto grants = std::make_shared<ScopeGrants>();

    std::vector<AuditRecord> records;
    InterceptorChain chain;
    chain.add(make_audit_interceptor(
        [&records](const AuditRecord& record) { records.push_back(record); }));
    chain.add(make_authorization_interceptor(policy, grants));

    Scope scope;
    scope.context.method = "Delete";
    const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });

    ASSERT_TRUE(outcome.has_value());
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].scope, "");
}

}  // namespace
