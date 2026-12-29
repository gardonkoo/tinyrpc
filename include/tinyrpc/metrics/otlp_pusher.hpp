#ifndef TINYRPC_METRICS_OTLP_PUSHER_HPP
#define TINYRPC_METRICS_OTLP_PUSHER_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/metrics/exemplar.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/util/internal/json_text.hpp"

namespace tinyrpc::metrics {

namespace detail {

// OTLP wants a metric's labels as `attributes`, the same KeyValue shape a span uses.
inline void append_attribute(std::string& out, std::string_view key, std::string_view value) {
    out += R"({"key":)";
    ::tinyrpc::util::internal::json_text::append_quoted(out, key);
    out += R"(,"value":{"stringValue":)";
    ::tinyrpc::util::internal::json_text::append_quoted(out, value);
    out += "}}";
}

// Nine significant digits: enough for a latency bound of 2.5 microseconds to survive as
// itself, and for a counter of seconds accumulated over a day to keep its microseconds. The
// formatter is the same one the Prometheus renderer uses, so the two encodings of one series
// round to the same number.
inline void append_double(std::string& out, double value) {
    char formatted[32];
    const int written = std::snprintf(formatted, sizeof(formatted), "%.9g", value);
    if (written > 0) {
        out.append(formatted, static_cast<std::size_t>(written));
    } else {
        out += '0';
    }
}

// Lowercase hex, which is how the OTLP JSON mapping spells the byte fields a collector decodes
// as ids -- the same spelling the trace exporter uses, because both are read by the same
// protobuf message.
inline void append_lower_hex(std::string& out, const std::uint8_t* bytes, std::size_t count) {
    char pair[3];
    for (std::size_t index = 0; index < count; ++index) {
        std::snprintf(pair, sizeof(pair), "%02x", bytes[index]);
        out += pair;
    }
}

// The attribute list every data point starts with. An unlabeled series still has to write an
// empty array rather than omit the field, because the collector reads it positionally.
inline void append_attributes(std::string& out, const Registry::Sample& sample) {
    out += R"("attributes":[)";
    for (std::size_t index = 0; index < sample.labels.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        append_attribute(out, sample.labels[index].first, sample.labels[index].second);
    }
    out += ']';
}

// The Exemplar messages of one data point, or nothing at all: the field is optional in the
// protocol, and an untraced deployment should not pay an empty array per series.
//
// `filteredAttributes` is left out on purpose -- nothing is filtered, because the exemplar is
// the whole label set of the series it sits next to, and repeating it would double the payload
// of every push. The value goes out on the same arm the data point itself uses: asInt for a
// counter's increment, asDouble for a histogram's seconds or a gauge's value.
inline void append_exemplars(std::string& out, const Registry::Sample& sample) {
    if (sample.exemplars.empty()) {
        return;
    }
    out += R"(,"exemplars":[)";
    for (std::size_t index = 0; index < sample.exemplars.size(); ++index) {
        const Exemplar& exemplar = sample.exemplars[index];
        if (index != 0) {
            out += ',';
        }
        out += '{';
        out += R"("timeUnixNano":)";
        ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, exemplar.time_unix_ns);
        if (sample.type == Registry::Type::Counter) {
            out += R"(,"asInt":)";
            ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, exemplar.delta);
        } else {
            out += R"(,"asDouble":)";
            append_double(out, exemplar.value);
        }
        // Big endian, the order the field has on the wire: an id written little endian would
        // decode into a different span and the link would open the wrong trace.
        std::uint8_t span_bytes[8];
        for (std::size_t byte = 0; byte < sizeof(span_bytes); ++byte) {
            span_bytes[byte] =
                static_cast<std::uint8_t>((exemplar.context.span_id >> (8 * (7 - byte))) & 0xFFU);
        }
        out += R"(,"spanId":")";
        append_lower_hex(out, span_bytes, sizeof(span_bytes));
        out += R"(","traceId":")";
        append_lower_hex(out, exemplar.context.trace_id.data(), exemplar.context.trace_id.size());
        out += R"("})";
    }
    out += ']';
}

inline void append_timestamps(std::string& out, std::uint64_t start_unix_nano,
                              std::uint64_t now_unix_nano) {
    out += R"(,"startTimeUnixNano":)";
    ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, start_unix_nano);
    out += R"(,"timeUnixNano":)";
    ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, now_unix_nano);
}

// A Gauge or a Sum data point. A counter goes out as `asInt`, which is exact; a gauge goes out
// as `asDouble`. OTLP allows either on both, and a counter that is converted through a double
// would start rounding once it passed 2^53 -- unlikely, and free to avoid.
inline void append_number_point(std::string& out, const Registry::Sample& sample,
                                std::uint64_t start_unix_nano, std::uint64_t now_unix_nano) {
    out += '{';
    append_attributes(out, sample);
    append_timestamps(out, start_unix_nano, now_unix_nano);
    if (sample.type == Registry::Type::Counter) {
        out += R"(,"asInt":)";
        ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, sample.counter);
    } else {
        out += R"(,"asDouble":)";
        append_double(out, sample.gauge);
    }
    append_exemplars(out, sample);
    out += '}';
}

// A Histogram data point. `bucketCounts` is one longer than `explicitBounds`, holds
// non-cumulative counts, and the registry already stores them that way: bucket i counts the
// observations that landed between bound i-1 and bound i, and the last entry is the overflow
// above the largest bound. `sum` is in seconds, the unit the sample was recorded in.
inline void append_histogram_point(std::string& out, const Registry::Sample& sample,
                                   std::uint64_t start_unix_nano, std::uint64_t now_unix_nano) {
    out += '{';
    append_attributes(out, sample);
    append_timestamps(out, start_unix_nano, now_unix_nano);
    out += R"(,"count":)";
    ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, sample.count);
    out += R"(,"sum":)";
    append_double(out, static_cast<double>(sample.sum_nanoseconds) / 1.0e9);
    out += R"(,"bucketCounts":[)";
    for (std::size_t index = 0; index < sample.buckets.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, sample.buckets[index]);
    }
    out += R"(],"explicitBounds":[)";
    for (std::size_t index = 0; index < kDefaultHistogramBounds.size(); ++index) {
        if (index != 0) {
            out += ',';
        }
        append_double(out, kDefaultHistogramBounds[index]);
    }
    out += ']';
    append_exemplars(out, sample);
    out += '}';
}

}  // namespace detail

// Encodes a registry snapshot as an OTLP/JSON ExportMetricsServiceRequest body.
//
// The same shape decisions the trace exporter makes: hand written rather than generated,
// camelCase field names, int64 fields as strings, and a free function so the encoding can be
// checked against the specification without a collector or a socket.
//
// Counters become a monotonic Sum and histograms a Histogram, both with
// `aggregationTemporality: 2` (cumulative): these are process lifetime totals that only ever
// grow, and a delta encoding would have to remember the previous scrape to subtract it.
// `start_time_unix_nano` is therefore the moment the exporter started rather than the moment
// the series was created -- the registry does not track that, and the difference only matters
// to a collector that computes rates over a window it chooses itself.
//
// A data point carries its exemplars when the registry was fed trace contexts, which is what
// turns a spike in a latency chart into a link to one of the requests behind it. One per
// histogram bucket, so the slow tail keeps its own link even while most traffic is fast.
inline std::string encode_otlp_metrics_json(const std::vector<Registry::Sample>& samples,
                                            std::string_view service_name,
                                            std::uint64_t start_unix_nano,
                                            std::uint64_t now_unix_nano) {
    std::string out;
    out.reserve(256 + samples.size() * 256);
    out += R"({"resourceMetrics":[{"resource":{"attributes":[)";
    detail::append_attribute(out, "service.name", service_name);
    out += R"(]},"scopeMetrics":[{"scope":{"name":"tinyrpc"},"metrics":[)";

    for (std::size_t index = 0; index < samples.size(); ++index) {
        const Registry::Sample& sample = samples[index];
        if (index != 0) {
            out += ',';
        }
        out += R"({"name":)";
        ::tinyrpc::util::internal::json_text::append_quoted(out, sample.name);
        if (!sample.help.empty()) {
            out += R"(,"description":)";
            ::tinyrpc::util::internal::json_text::append_quoted(out, sample.help);
        }
        switch (sample.type) {
            case Registry::Type::Counter:
                out += R"(,"unit":"1","sum":{"dataPoints":[)";
                detail::append_number_point(out, sample, start_unix_nano, now_unix_nano);
                out += R"(],"aggregationTemporality":2,"isMonotonic":true}})";
                break;
            case Registry::Type::Gauge:
                out += R"(,"unit":"1","gauge":{"dataPoints":[)";
                detail::append_number_point(out, sample, start_unix_nano, now_unix_nano);
                out += "]}";
                break;
            case Registry::Type::Histogram:
                out += R"(,"unit":"s","histogram":{"dataPoints":[)";
                detail::append_histogram_point(out, sample, start_unix_nano, now_unix_nano);
                out += R"(],"aggregationTemporality":2}})";
                break;
        }
    }

    out += "]}]}]}";
    return out;
}

// Composition knobs for the OTLP metric sink.
struct OtlpMetricsOptions {
    // Collector path. OTLP over HTTP puts the signal in the path, not in the body.
    std::string path = "/v1/metrics";
    // resource attribute the collector files these series under.
    std::string service_name = "tinyrpc";
    http::HttpClientOptions client{};
};

// Posts one registry snapshot to an OTLP/HTTP collector.
//
// Blocking on purpose, like the trace exporter: `http::HttpClient` answers synchronously, and
// this class is meant to sit behind OtlpMetricsPusher, where the calling thread is the pusher's
// own. The socket itself is not worked here -- the dial, the writes and the reads happen on the
// loop the client owns -- but the caller still waits for the answer, so attaching this to a
// reactor would park that reactor for one round trip, and a scrape that hangs would stop it
// instead of one export.
//
// A failed delivery is counted, never retried: the next interval carries the next snapshot,
// and the whole point of a cumulative encoding is that the next snapshot is a complete answer.
// Retrying would only queue bodies behind a collector that is already not reading.
class OtlpMetricsExporter {
public:
    using Options = OtlpMetricsOptions;

    OtlpMetricsExporter(std::string host, std::uint16_t port, Registry& registry,
                        Options options = {})
        : client_(std::move(host), port, options.client),
          registry_(registry),
          path_(std::move(options.path)),
          service_name_(std::move(options.service_name)),
          start_unix_nano_(detail::now_unix_nanoseconds()) {}

    // Returns the collector's status when it answered 2xx, and the transport error otherwise.
    // A non-2xx answer is a refusal rather than a transport failure, so it comes back as
    // IO_ERROR with the status kept in last_status() -- the same split the trace exporter makes.
    Expected<int> push() {
        const std::vector<Registry::Sample> samples = registry_.snapshot();
        const std::string body = encode_otlp_metrics_json(samples, service_name_, start_unix_nano_,
                                                          detail::now_unix_nanoseconds());
        const auto response = client_.post(path_, body, "application/json");
        last_sample_count_.store(samples.size(), std::memory_order_relaxed);
        if (!response) {
            failed_pushes_.fetch_add(1, std::memory_order_relaxed);
            return response.error();
        }
        last_status_.store(response.value().status, std::memory_order_relaxed);
        if (response.value().status < 200 || response.value().status >= 300) {
            failed_pushes_.fetch_add(1, std::memory_order_relaxed);
            return ErrorCode::IO_ERROR;
        }
        pushed_snapshots_.fetch_add(1, std::memory_order_relaxed);
        pushed_samples_.fetch_add(samples.size(), std::memory_order_relaxed);
        return response.value().status;
    }

    // Snapshots the collector accepted.
    std::uint64_t pushed_snapshot_count() const noexcept {
        return pushed_snapshots_.load(std::memory_order_relaxed);
    }

    // Series across the accepted snapshots, which is the number an ingest bill is computed from.
    std::uint64_t pushed_sample_count() const noexcept {
        return pushed_samples_.load(std::memory_order_relaxed);
    }

    // Snapshots that did not make it: no answer, or an answer that was not 2xx.
    std::uint64_t failed_push_count() const noexcept {
        return failed_pushes_.load(std::memory_order_relaxed);
    }

    // Status of the last refused snapshot, zero when the failure was at the transport level.
    int last_status() const noexcept { return last_status_.load(std::memory_order_relaxed); }

    // Series in the snapshot the last push encoded, accepted or not.
    std::size_t last_sample_count() const noexcept {
        return last_sample_count_.load(std::memory_order_relaxed);
    }

    const std::string& path() const noexcept { return path_; }

private:
    http::HttpClient client_;
    Registry& registry_;
    std::string path_;
    std::string service_name_;
    std::uint64_t start_unix_nano_ = 0;
    std::atomic<std::uint64_t> pushed_snapshots_{0};
    std::atomic<std::uint64_t> pushed_samples_{0};
    std::atomic<std::uint64_t> failed_pushes_{0};
    std::atomic<std::size_t> last_sample_count_{0};
    std::atomic<int> last_status_{0};
};

// Pushes the registry on a schedule from one background thread.
//
// This is the half Prometheus cannot provide: a scrape has to reach the process, which a
// batch job, a server behind a NAT or a short lived worker cannot arrange. Here the process
// dials the collector instead, on an interval of its own.
//
// The thread waits out the interval, then pushes with no lock held, so `stop()` never waits
// behind a collector that is not answering for longer than one request timeout. Destruction
// stops the loop, which means a destroyed pusher has finished the request it was in.
class OtlpMetricsPusher {
public:
    OtlpMetricsPusher(std::shared_ptr<OtlpMetricsExporter> exporter,
                      std::uint32_t interval_ms = METRICS_PUSH_INTERVAL_MS)
        : exporter_(std::move(exporter)),
          interval_ms_(interval_ms == 0 ? METRICS_PUSH_INTERVAL_MS : interval_ms) {}

    ~OtlpMetricsPusher() { stop(); }

    OtlpMetricsPusher(const OtlpMetricsPusher&) = delete;
    OtlpMetricsPusher& operator=(const OtlpMetricsPusher&) = delete;

    // Starts the loop. A second call while running does nothing, so a start path that runs
    // twice does not end up with two threads posting the same table.
    void start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) {
            return;
        }
        stopping_ = false;
        running_ = true;
        worker_ = std::thread([this] { run(); });
    }

    // Stops the loop and waits for the request in flight, if any. Idempotent.
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) {
                return;
            }
            stopping_ = true;
        }
        wake_.notify_all();
        std::thread worker;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            worker = std::move(worker_);
            running_ = false;
        }
        if (worker.joinable()) {
            worker.join();
        }
    }

    bool running() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return running_;
    }

    std::uint32_t interval_ms() const noexcept { return interval_ms_; }

    const std::shared_ptr<OtlpMetricsExporter>& exporter() const noexcept { return exporter_; }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stopping_) {
            // The predicate is what makes a spurious wakeup safe: only a stop ends the loop,
            // and an interval that elapsed is not a stop.
            if (wake_.wait_for(lock, std::chrono::milliseconds(interval_ms_),
                               [this] { return stopping_; })) {
                return;
            }
            lock.unlock();
            // Paid on this thread, with no lock held: a slow collector must not make stop()
            // wait for the mutex it cannot acquire, and must not stall a start() either.
            (void)exporter_->push();
            lock.lock();
        }
    }

    std::shared_ptr<OtlpMetricsExporter> exporter_;
    std::uint32_t interval_ms_ = METRICS_PUSH_INTERVAL_MS;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::thread worker_;
    bool stopping_ = false;
    bool running_ = false;
};

}  // namespace tinyrpc::metrics

#endif  // TINYRPC_METRICS_OTLP_PUSHER_HPP