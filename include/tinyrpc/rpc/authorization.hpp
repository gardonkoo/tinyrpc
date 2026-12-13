#ifndef TINYRPC_RPC_AUTHORIZATION_HPP
#define TINYRPC_RPC_AUTHORIZATION_HPP

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::rpc {

// Which permission a method needs. keyed by "service.method"; two wildcards exist and
// both are deliberate:
//
//   "service.*"  every method of one service -- a table that had to name every method
//                would be out of date the moment a method is added
//   "*"          everything -- the default deny is spelled as "no rule", not as this,
//                so an operator writing "*" means it
//
// Precedence is exact, then service wildcard, then global: the most specific rule wins,
// because the reason to write a service level rule is to make an exception to a global
// one and not to be overridden by it.
class ScopePolicy {
public:
    // An empty scope means "no rule", which is how a method stays open. It is not the
    // same as a scope nobody holds: that one is a rule that refuses everybody, and the
    // difference is the whole point of requiring a table rather than a flag.
    void require(std::string_view pattern, std::string_view scope) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string key(pattern);
        if (scope.empty()) {
            rules_.erase(key);
            return;
        }
        if (rules_.find(key) == rules_.end() && rules_.size() >= AUTHORIZATION_MAX_RULES) {
            // Bounded rather than unbounded: a table this large is a configuration
            // mistake, and silently accepting the 257th rule is how an operator ends up
            // trusting a rule that is not there.
            TINYRPC_LOG_ERROR("scope policy refused rule %s: %zu rules is the limit", key.c_str(),
                              AUTHORIZATION_MAX_RULES);
            return;
        }
        rules_[key] = std::string(scope);
    }

    // The scope `service.method` needs, or an empty string when no rule covers it.
    std::string required_scope(std::string_view service, std::string_view method) const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string exact(service);
        exact.push_back('.');
        exact.append(method);
        if (const auto it = rules_.find(exact); it != rules_.end()) {
            return it->second;
        }
        std::string wildcard(service);
        wildcard.append(".*");
        if (const auto it = rules_.find(wildcard); it != rules_.end()) {
            return it->second;
        }
        if (const auto it = rules_.find("*"); it != rules_.end()) {
            return it->second;
        }
        return std::string();
    }

    std::size_t rule_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rules_.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::string> rules_;
};

// Which permissions an identity holds. A grant of "*" is an administrator, written as a
// grant rather than as a bypass inside the link: one place decides, and the audit line
// records the scope that was asked for either way.
class ScopeGrants {
public:
    void grant(std::string_view identity, std::string_view scope) {
        if (identity.empty() || scope.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto& scopes = grants_[std::string(identity)];
        if (scopes.size() >= AUTHORIZATION_MAX_SCOPES_PER_CALLER &&
            scopes.find(std::string(scope)) == scopes.end()) {
            TINYRPC_LOG_ERROR("scope grants refused %zu-th scope for one caller",
                              AUTHORIZATION_MAX_SCOPES_PER_CALLER);
            return;
        }
        scopes.emplace(scope);
    }

    bool allows(std::string_view identity, std::string_view scope) const {
        if (identity.empty()) {
            // "May" cannot be answered without "who". An authorisation link in front of
            // a chain with no auth link therefore refuses everything, which is the
            // failure an operator sees immediately instead of the one they never notice.
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = grants_.find(std::string(identity));
        if (it == grants_.end()) {
            return false;
        }
        return it->second.find(std::string(scope)) != it->second.end() ||
               it->second.find("*") != it->second.end();
    }

    std::size_t scope_count(std::string_view identity) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = grants_.find(std::string(identity));
        return it == grants_.end() ? 0 : it->second.size();
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::set<std::string>> grants_;
};

// The link that answers "may this caller run this method", after the auth link has
// answered "who is this".
//
// Order matters and is the caller's to get right: added after the auth link, before the
// capacity link, so a refusal costs neither a worker slot nor a queue slot. Both tables
// are shared and const inside the closure, so a reload swaps a pointer instead of
// mutating a policy the running calls are reading.
inline Interceptor make_authorization_interceptor(std::shared_ptr<const ScopePolicy> policy,
                                                  std::shared_ptr<const ScopeGrants> grants) {
    return [policy = std::move(policy), grants = std::move(grants)](
               CallContext& context, const Next& next) -> Expected<Buffer> {
        const std::string scope = policy->required_scope(context.service, context.method);
        if (scope.empty()) {
            // No rule: the method is open, and recording a scope it did not need would
            // make an audit line claim a decision nobody made.
            return next();
        }
        context.attributes[kCallerScopeAttribute] = scope;
        const std::string identity = caller_identity_of(context);
        if (!grants->allows(identity, scope)) {
            TINYRPC_LOG_WARN("%.*s.%.*s refused: caller '%s' needs scope '%s'",
                             static_cast<int>(context.service.size()), context.service.data(),
                             static_cast<int>(context.method.size()), context.method.data(),
                             identity.c_str(), scope.c_str());
            return ErrorCode::PERMISSION_DENIED;
        }
        return next();
    };
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_AUTHORIZATION_HPP
