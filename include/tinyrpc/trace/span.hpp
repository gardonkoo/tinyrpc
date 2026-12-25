#ifndef TINYRPC_TRACE_SPAN_HPP
#define TINYRPC_TRACE_SPAN_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "tinyrpc/codec/frame.hpp"

namespace tinyrpc::trace {

// Which side of a call produced the span. One hop is recorded by both ends under
// the same ids, so without this a collector sees two records per call and no way to
// tell which one came from where.
enum class SpanKind : std::uint8_t {
    SERVER = 0,
    CLIENT = 1,
};

// One finished request, in the shape an exporter hands on: the ids that tie it to
// the rest of the trace, what was called, when it started, how long it took and
// how it ended.
struct SpanRecord {
    codec::TraceId trace_id{};
    std::uint64_t span_id = 0;
    // The span that made the call this one belongs to, zero when nothing did. Without it
    // the records of one trace are a bag of ids with no shape: a collector cannot tell one
    // hop from two siblings, and nothing can be drawn as a tree.
    std::uint64_t parent_span_id = 0;
    std::string service;
    std::string method;
    SpanKind kind = SpanKind::SERVER;
    // Which backend the client sent the attempt to, empty when there is none — a
    // server does not know the name its caller gave it, and a client that was
    // rejected before a node was chosen has nothing to name.
    std::string peer;
    // Start of the span, unix epoch nanoseconds, from the wall clock: it has to be
    // comparable with the timestamps of other machines.
    std::uint64_t start_unix_ns = 0;
    // Elapsed time from the steady clock, so a clock step cannot make a span look
    // negative or a century long.
    std::uint64_t duration_ns = 0;
    codec::RpcStatus status = codec::RpcStatus::OK;
};

// A request being served, timed from the moment its frame was decoded.
//
// Two clocks on purpose: the wall clock stamps the start, the steady clock
// measures the duration. A default constructed span is inactive, which is what a
// server without an exporter holds: every accessor is then a cheap no-op and the
// request path does no id or clock work at all.
class Span {
public:
    using Clock = std::chrono::steady_clock;

    Span() noexcept = default;

    Span(codec::TraceId trace_id, std::uint64_t span_id, std::uint64_t parent_span_id,
         bool sampled) noexcept
        : active_(true),
          sampled_(sampled),
          trace_id_(trace_id),
          span_id_(span_id),
          parent_span_id_(parent_span_id),
          started_(Clock::now()),
          started_unix_ns_(wall_now_ns()) {}

    bool active() const noexcept { return active_; }

    // False when the request must not be exported. The span still carries ids,
    // because they are what the next hop decides its own verdict from.
    bool sampled() const noexcept { return active_ && sampled_; }

    const codec::TraceId& trace_id() const noexcept { return trace_id_; }

    std::uint64_t span_id() const noexcept { return span_id_; }

    std::uint64_t parent_span_id() const noexcept { return parent_span_id_; }

    // The record of `service`.`method` finishing with `status` now.
    SpanRecord record(std::string_view service, std::string_view method, codec::RpcStatus status,
                      SpanKind kind = SpanKind::SERVER) const {
        SpanRecord record;
        record.trace_id = trace_id_;
        record.span_id = span_id_;
        record.parent_span_id = parent_span_id_;
        record.service = std::string(service);
        record.method = std::string(method);
        record.kind = kind;
        record.start_unix_ns = started_unix_ns_;
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started_).count();
        record.duration_ns = elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0;
        record.status = status;
        return record;
    }

private:
    static std::uint64_t wall_now_ns() noexcept {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        return nanos > 0 ? static_cast<std::uint64_t>(nanos) : 0;
    }

    bool active_ = false;
    bool sampled_ = false;
    codec::TraceId trace_id_{};
    std::uint64_t span_id_ = 0;
    std::uint64_t parent_span_id_ = 0;
    Clock::time_point started_{};
    std::uint64_t started_unix_ns_ = 0;
};

namespace detail {

// xorshift64* over a per thread state. Ids only have to be unique, not
// unpredictable, so this avoids a syscall per sampled request. The state is seeded
// from the steady clock and the address of the state itself, which differs per
// thread, so two reactors starting in the same nanosecond still diverge.
inline std::uint64_t next_random() noexcept {
    constexpr std::uint64_t kSeedFallback = 0x9E3779B97F4A7C15ULL;
    constexpr std::uint64_t kMultiplier = 0x2545F4914F6CDD1DULL;
    static thread_local std::uint64_t state = 0;
    if (state == 0) {
        const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        state = static_cast<std::uint64_t>(ticks);
        state ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&state));
        if (state == 0) {
            state = kSeedFallback;
        }
    }
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * kMultiplier;
}

}  // namespace detail

// A fresh 16 byte trace id, never all zero: an id of zeros is what "no trace" looks
// like on the wire, so minting it would defeat the point.
inline codec::TraceId new_trace_id() noexcept {
    codec::TraceId id{};
    std::uint64_t low = detail::next_random();
    std::uint64_t high = detail::next_random();
    if (low == 0 && high == 0) {
        low = 1;
    }
    for (std::size_t index = 0; index < sizeof(low); ++index) {
        id[index] = static_cast<std::uint8_t>((low >> (8 * index)) & 0xFFU);
        id[index + sizeof(low)] = static_cast<std::uint8_t>((high >> (8 * index)) & 0xFFU);
    }
    return id;
}

// A fresh span id, never zero, which is what "no span" looks like on the wire.
inline std::uint64_t new_span_id() noexcept {
    const std::uint64_t id = detail::next_random();
    return id == 0 ? 1 : id;
}

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_SPAN_HPP
