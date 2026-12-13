#ifndef TINYRPC_RPC_IDENTITY_LIMIT_HPP
#define TINYRPC_RPC_IDENTITY_LIMIT_HPP

#include <memory>
#include <string_view>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/peer_limit.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::rpc {

// Refuses a call with RESOURCE_EXHAUSTED when the identity behind it is over its bucket.
//
// Placed after the auth link, because an identity only exists once something resolved one;
// and before the per method capacity link, because "this tenant is too loud" is a cheaper
// answer than "this method is full" and it keeps one tenant from consuming the capacity a
// different tenant needed.
//
// A call with no identity is charged against its aggregated peer instead. That is not a
// courtesy: a deployment that has not enabled auth would otherwise gain a second, unlimited
// path through the same server, and the per peer shed already exists for exactly this case.
inline Interceptor make_identity_limit_interceptor(
    std::shared_ptr<governance::IdentityRateLimiter> limiter) {
    return [limiter = std::move(limiter)](CallContext& context,
                                          const Next& next) -> Expected<Buffer> {
        std::string_view identity;
        const auto attribute = context.attributes.find(kCallerIdentityAttribute);
        if (attribute != context.attributes.end()) {
            identity = attribute->second;
        }
        if (!limiter->allow_identity(identity, governance::peer_key(context.peer), peer_now_ms())) {
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        return next();
    };
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_IDENTITY_LIMIT_HPP
