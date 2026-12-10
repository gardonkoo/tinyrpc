#ifndef TINYRPC_NET_ACCEPT_DISPATCHER_HPP
#define TINYRPC_NET_ACCEPT_DISPATCHER_HPP

#include <cstddef>

namespace tinyrpc::net {

// Picks the reactor that owns the next accepted connection.
//
// The server accepts on a single listener and hands each connection to the next
// reactor in turn, so the spread does not depend on the kernel's SO_REUSEPORT
// hash. This is an accept side concern and has nothing to do with the client
// side LoadBalancer that chooses a BackendNode for a call; keeping the two names
// apart avoids reading one as the other.
class AcceptDispatcher {
public:
    explicit AcceptDispatcher(std::size_t reactor_count = 1) noexcept
        : reactor_count_(reactor_count == 0 ? 1 : reactor_count) {}

    // Returns the reactor index for the next connection and advances the cursor.
    std::size_t next() noexcept {
        const std::size_t reactor = next_;
        next_ = reactor + 1 == reactor_count_ ? 0 : reactor + 1;
        return reactor;
    }

    std::size_t reactor_count() const noexcept { return reactor_count_; }

    void reset() noexcept { next_ = 0; }

private:
    std::size_t reactor_count_;
    std::size_t next_ = 0;
};

}  // namespace tinyrpc::net

#endif  // TINYRPC_NET_ACCEPT_DISPATCHER_HPP
