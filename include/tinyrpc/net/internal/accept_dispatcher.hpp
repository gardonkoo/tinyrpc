#ifndef TINYRPC_NET_ACCEPT_DISPATCHER_HPP
#define TINYRPC_NET_ACCEPT_DISPATCHER_HPP

#include <cstddef>
#include <cstdint>

namespace tinyrpc::net::internal {

// Picks the reactor that owns the next accepted connection.
//
// The server accepts on a single listener and hands each connection to the next
// reactor in turn, so reactor assignment stays deterministic and under server
// control. This is an accept side concern and has nothing to do with the client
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

// The weighted variant: given one cost per reactor, picks the cheapest one. `cursor` breaks
// a tie, which keeps two equally loaded reactors alternating instead of the lowest index
// taking every connection until it is measurably behind. Costs are read by the caller --
// the dispatcher never looks at a reactor itself -- so the decision stays a pure function
// of the numbers it is handed and can be reasoned about, and tested, without sockets.
inline std::size_t weighted_pick(const std::uint64_t* costs, std::size_t cursor,
                                 std::size_t count) noexcept {
    if (count == 0) {
        return 0;
    }
    // The cursor is a reactor index, so it is already inside the range; clamping only keeps
    // a caller that passes something else from reading outside the array.
    const std::size_t preferred = cursor < count ? cursor : 0;
    std::size_t best = preferred;
    std::uint64_t best_cost = costs[preferred];
    for (std::size_t index = 0; index < count; ++index) {
        if (costs[index] < best_cost) {
            best = index;
            best_cost = costs[index];
        }
    }
    return best;
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_ACCEPT_DISPATCHER_HPP
