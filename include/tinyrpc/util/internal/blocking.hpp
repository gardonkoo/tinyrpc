#ifndef TINYRPC_UTIL_BLOCKING_HPP
#define TINYRPC_UTIL_BLOCKING_HPP

#include <cstdint>

namespace tinyrpc::util::internal {

// A thread that has promised not to park.
//
// A retry link waits between attempts. On a thread the caller owns that is a normal
// backoff; on a reactor thread, or any thread an embedder declared shared, it is an outage
// with a delay attached, because every other connection on that loop stops while one call
// sleeps out its backoff. The flag makes that promise enforceable instead of a comment in
// a manual: the reactor marks its thread while it dispatches, and a link that finds itself
// there skips the wait rather than trusting the deployment to have known.
//
// Nestable, because a handler may hand work back to the same loop that dispatched it.
namespace detail {

inline thread_local std::uint32_t blocking_forbidden_depth = 0;

}  // namespace detail

inline bool blocking_forbidden() noexcept {
    return detail::blocking_forbidden_depth != 0;
}

// Marks the current thread for the lifetime of the scope.
class BlockingForbiddenScope {
public:
    BlockingForbiddenScope() noexcept { ++detail::blocking_forbidden_depth; }

    ~BlockingForbiddenScope() { --detail::blocking_forbidden_depth; }

    BlockingForbiddenScope(const BlockingForbiddenScope&) = delete;
    BlockingForbiddenScope& operator=(const BlockingForbiddenScope&) = delete;
    BlockingForbiddenScope(BlockingForbiddenScope&&) = delete;
    BlockingForbiddenScope& operator=(BlockingForbiddenScope&&) = delete;
};

}  // namespace tinyrpc::util::internal

#endif  // TINYRPC_UTIL_BLOCKING_HPP
