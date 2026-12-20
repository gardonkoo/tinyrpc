#ifndef TINYRPC_RPC_PEER_LIMIT_HPP
#define TINYRPC_RPC_PEER_LIMIT_HPP

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace tinyrpc::rpc {

// The slot the built-in peer shed fills. The server refuses to wire its own limiter into a
// chain that already carries this name, so a hand-wired one and the default cannot both run.
inline constexpr char PEER_LIMIT_LINK_NAME[] = "governance.peer_limit";

// Milliseconds on the monotonic clock, which is what a token bucket needs: wall clock
// steps would hand a peer a fresh burst every time NTP corrects the machine.
inline std::uint64_t peer_now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

// Refuses a call with RESOURCE_EXHAUSTED when its aggregated peer is over its bucket or
// its connection is holding too many unanswered calls.
//
// Placed after auth and authorisation so a shed peer is one that has already been
// identified -- an unauthenticated flood is refused more cheaply by those links, and this
// one is for the caller that is who it says it is and is still too loud.
inline InterceptorLink make_peer_limit_interceptor(
    std::shared_ptr<governance::PeerRateLimiter> limiter) {
    Interceptor link =
        [limiter = std::move(limiter)](CallContext& context, const Next& next) -> Expected<Buffer> {
            if (!limiter->allow_peer(context.peer, peer_now_ms())) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            if (!limiter->allow_connection(context.connection_id)) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            // The connection slot is given back however the rest of the chain exits, so a
            // refusal deeper in cannot leak capacity and turn the cap into a slow refusal of
            // everything this connection sends. For a deferred chain it stays held until the
            // call's completion hook runs, because the handler has not answered yet when
            // admission returns.
            bool release_by_hook = false;
            struct Release {
                governance::PeerRateLimiter& limiter;
                std::uint64_t connection_id;
                const bool& release_by_hook;
                ~Release() {
                    if (!release_by_hook) {
                        limiter.release_connection(connection_id);
                    }
                }
            } release{*limiter, context.connection_id, release_by_hook};
            if (context.deferred_completion()) {
                const std::uint64_t connection_id = context.connection_id;
                context.on_complete([limiter, connection_id](const Expected<Buffer>&) {
                    limiter->release_connection(connection_id);
                });
                release_by_hook = true;
            }
            return next();
        };
    // Admission only: this link refuses or passes the call on, and never touches the reply.
    return InterceptorLink{PEER_LIMIT_LINK_NAME, std::move(link), false};
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_PEER_LIMIT_HPP
