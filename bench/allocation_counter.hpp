// Counting the allocations one reply costs.
//
// A benchmark that says "zero allocations" has to be counting something specific. What it
// counts here is the process allocator: a handler builds its reply out of std::string and
// std::vector, so anything narrower would count this file's guesses instead of the cost of the
// reply path. The replacements live in allocation_counter.cpp and only the RPC benchmark links
// them, because a header-only library cannot take over operator new for its users and should
// not pretend the numbers below are about their builds.

#ifndef TINYRPC_BENCH_ALLOCATION_COUNTER_HPP
#define TINYRPC_BENCH_ALLOCATION_COUNTER_HPP

#include <cstddef>

namespace bench_count {

// Allocations made since the process started. Monotonic, relaxed: a benchmark thread reads the
// difference across the call it measures, and nothing here synchronises anything.
std::size_t allocations() noexcept;

// Adds to the same count without allocating. Exists for tests of the counter itself and for a
// caller that wants to record a known cost alongside the measured one.
void note(std::size_t count) noexcept;

}  // namespace bench_count

#endif  // TINYRPC_BENCH_ALLOCATION_COUNTER_HPP
