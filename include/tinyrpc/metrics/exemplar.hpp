#ifndef TINYRPC_METRICS_EXEMPLAR_HPP
#define TINYRPC_METRICS_EXEMPLAR_HPP

#include <array>
#include <chrono>
#include <cstdint>

namespace tinyrpc::metrics {

namespace detail {

// Epoch nanoseconds from the system clock, the unit every OTLP timestamp is in.
inline std::uint64_t now_unix_nanoseconds() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

}  // namespace detail

// The ids of the request a measurement came from: the same 16 and 8 bytes the frame carries
// and the trace exporter writes, spelled here as plain bytes so the metric side names them
// without including the codec or the tracer.
struct TraceContext {
    std::array<std::uint8_t, 16> trace_id{};
    std::uint64_t span_id = 0;

    // Both halves have to be there. An all zero trace id is what "no trace" looks like on the
    // wire and a span id of zero is what "no span" looks like, so recording either would store
    // a link to a trace that does not exist -- and an exemplar that opens an empty trace is
    // worse than no exemplar, because an operator spends a minute finding that out.
    bool valid() const noexcept {
        if (span_id == 0) {
            return false;
        }
        for (const std::uint8_t byte : trace_id) {
            if (byte != 0) {
                return true;
            }
        }
        return false;
    }
};

// One measurement together with the trace it came from, in the shape OTLP's Exemplar message
// carries it. The ids are what a collector stores next to the data point so an operator can
// click a spike in a latency chart and land on a request that produced it.
//
// What goes in the value is the measurement this call made, not the state of the series after
// it: `value` is the seconds of one observation or the new value of a gauge, and `delta` is the
// increment a counter was moved by. The data point the exemplar hangs off already publishes the
// running total, so repeating it here would be one number stored twice at best -- and at worst
// a dot drawn at 42000 on a chart whose whole subject is a rate of 5 per second, which is the
// chart an operator actually opens. OpenMetrics' own counter example is the same shape
// (`http_requests_total 1027 ... # {trace_id="..."} 1.0`): the sample carries the total, the
// exemplar carries the one event.
//
// Which arm the encoder writes is decided by the metric's type rather than by a flag here, so
// the two can never disagree: `delta` on asInt, `value` on asDouble.
struct Exemplar {
    TraceContext context;
    double value = 0.0;
    std::uint64_t delta = 0;
    std::uint64_t time_unix_ns = 0;
};

}  // namespace tinyrpc::metrics

#endif  // TINYRPC_METRICS_EXEMPLAR_HPP