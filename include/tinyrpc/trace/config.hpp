#ifndef TINYRPC_TRACE_CONFIG_HPP
#define TINYRPC_TRACE_CONFIG_HPP

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/trace/batch_exporter.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/otlp_exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"

namespace tinyrpc::trace {

// A `[trace]` section resolved to the choices a pipeline needs.
//
// Plain aggregate with the same defaults the rest of the library documents, so a program
// can fill in only what it cares about and hand the result to make_trace_pipeline. Every
// INI key in docs/config_spec.md maps one to one onto these fields.
struct TraceOptions {
    // Off by default, and that default is the feature: with tracing off the request path
    // mints no ids it would not have minted anyway, reads no extra clock and produces no
    // record, so a deployment that never traces pays nothing for the code being there.
    bool enabled = false;
    // OTLP/HTTP collector as `host:port`, required once enabled is true. The host is what
    // http::HttpClient accepts, an IPv4 literal.
    std::string endpoint;
    // Resource attribute every batch is filed under. It is what an operator searches for
    // first, so it is a setting rather than the project name.
    std::string service_name = "tinyrpc";
    // Signal path on the collector: OTLP over HTTP carries the signal in the path, not in
    // the body.
    std::string path = "/v1/traces";
    // Share of traces kept, 0..1, quantized to 1 / TRACE_SAMPLE_BUCKET_COUNT by
    // RatioSampler. The two ends are exact and skip the hash entirely.
    double sample_ratio = 1.0;
    // BatchExporter knobs: records per POST, backlog before spans are dropped, and the
    // longest a span waits in the queue of an otherwise idle process.
    std::size_t batch_max_spans = TRACE_BATCH_MAX_SPANS;
    std::size_t batch_queue_max_spans = TRACE_BATCH_QUEUE_MAX_SPANS;
    std::uint32_t flush_interval_ms = TRACE_BATCH_FLUSH_INTERVAL_MS;
    // One POST to the collector: connect deadline, and the deadline for the write and for
    // the answer.
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    std::uint32_t request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
};

namespace detail {

// Splits the `host:port` an endpoint is written in. The port is range checked here because
// a value that truncated to a valid uint16 would otherwise be dialled somewhere else
// entirely, and rfind keeps a bracketed literal intact instead of splitting at its first
// colon.
inline Expected<std::pair<std::string, std::uint16_t>> split_endpoint(std::string_view endpoint) {
    const std::size_t colon = endpoint.rfind(':');
    if (endpoint.empty() || colon == std::string_view::npos || colon == 0 ||
        colon + 1 == endpoint.size()) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    const std::string_view port_text = endpoint.substr(colon + 1);
    std::uint32_t port = 0;
    const char* first = port_text.data();
    const char* last = port_text.data() + port_text.size();
    const auto [ptr, ec] = std::from_chars(first, last, port, 10);
    if (ec != std::errc() || ptr != last) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    if (port == 0 || port > 65535) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    return std::make_pair(std::string(endpoint.substr(0, colon)), static_cast<std::uint16_t>(port));
}

// Reads an optional count into `target` only when the key is present, so an absent key
// keeps the default the caller started from. Negative, too small and too large are one
// error: the value does not describe a count this component can honour.
inline Expected<void> read_bounded(const config::IniDocument& document, std::string_view section,
                                   std::string_view key, std::uint64_t minimum,
                                   std::uint64_t maximum, std::size_t& target) {
    if (!document.has_key(section, key)) {
        return {};
    }
    const auto value = document.get_int(section, key);
    if (!value) {
        return value.error();
    }
    if (value.value() < 0 || static_cast<std::uint64_t>(value.value()) < minimum ||
        static_cast<std::uint64_t>(value.value()) > maximum) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    target = static_cast<std::size_t>(value.value());
    return {};
}

inline Expected<void> read_bounded(const config::IniDocument& document, std::string_view section,
                                   std::string_view key, std::uint64_t minimum,
                                   std::uint64_t maximum, std::uint32_t& target) {
    std::size_t wide = target;
    const auto status = read_bounded(document, section, key, minimum, maximum, wide);
    if (!status) {
        return status.error();
    }
    target = static_cast<std::uint32_t>(wide);
    return {};
}

}  // namespace detail

// Checks everything a pipeline needs, including the parts an INI file cannot express badly
// but a caller assembling TraceOptions by hand can. Called by both entry points, so neither
// trusts the other, and cheap enough that checking twice costs nothing.
//
// The fields are checked whether or not tracing is on: a section that could not be honoured
// is a mistake today, and refusing it at startup is cheaper than finding out on the day
// someone flips `enabled`. Only the endpoint requirement follows the switch, because that
// is the one thing an untraced deployment legitimately leaves out.
inline Expected<void> validate_trace_options(const TraceOptions& options) {
    if (options.enabled && options.endpoint.empty()) {
        // A missing endpoint is a missing setting, not a malformed one: `enabled` is the
        // switch, so it is the key that names the requirement.
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }
    if (!options.endpoint.empty()) {
        if (const auto endpoint = detail::split_endpoint(options.endpoint); !endpoint) {
            return endpoint.error();
        }
    }
    if (options.service_name.empty() ||
        options.service_name.size() > TRACE_MAX_SERVICE_NAME_LENGTH) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.path.empty() || options.path.front() != '/' ||
        options.path.size() > TRACE_MAX_HTTP_PATH_LENGTH) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (!std::isfinite(options.sample_ratio) || options.sample_ratio < 0.0 ||
        options.sample_ratio > 1.0) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.batch_max_spans == 0 || options.batch_max_spans > TRACE_CONFIG_MAX_BATCH_SPANS) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.batch_queue_max_spans < options.batch_max_spans ||
        options.batch_queue_max_spans > TRACE_CONFIG_MAX_QUEUE_SPANS) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.flush_interval_ms == 0 ||
        options.flush_interval_ms > TRACE_CONFIG_MAX_FLUSH_INTERVAL_MS) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.connect_timeout_ms == 0 ||
        options.connect_timeout_ms > TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (options.request_timeout_ms == 0 ||
        options.request_timeout_ms > TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    return {};
}

// Resolves the `[trace]` section. A missing section is a disabled pipeline with the
// documented defaults rather than an error: every deployment starts untraced, and most
// never add the section, so making it mandatory would only teach people to write one they
// do not read.
//
// Unknown keys are ignored, because the INI dialect carries no schema anywhere in this
// project. Every key this function does know is strict: a value that cannot be read fails
// the section instead of leaving a default behind, because starting with a sample rate
// nobody asked for is worse than not starting at all.
inline Expected<TraceOptions> parse_trace_options(const config::IniDocument& document,
                                                  std::string_view section = "trace") {
    TraceOptions options;
    if (!document.has_section(section)) {
        return options;
    }

    if (document.has_key(section, "enabled")) {
        const auto enabled = document.get_bool(section, "enabled");
        if (!enabled) {
            return enabled.error();
        }
        options.enabled = enabled.value();
    }
    if (document.has_key(section, "endpoint")) {
        const auto endpoint = document.get(section, "endpoint");
        if (!endpoint) {
            return endpoint.error();
        }
        options.endpoint.assign(endpoint.value());
    }
    if (document.has_key(section, "service_name")) {
        const auto service_name = document.get(section, "service_name");
        if (!service_name) {
            return service_name.error();
        }
        options.service_name.assign(service_name.value());
    }
    if (document.has_key(section, "path")) {
        const auto path = document.get(section, "path");
        if (!path) {
            return path.error();
        }
        options.path.assign(path.value());
    }
    if (document.has_key(section, "sample_ratio")) {
        const auto ratio = document.get_double(section, "sample_ratio");
        if (!ratio) {
            return ratio.error();
        }
        options.sample_ratio = ratio.value();
    }

    // One block per bounded count. The bound is what tells a present-but-nonsense value
    // from an absent one; an absent key leaves the field alone, so the default survives.
    if (const auto status =
            detail::read_bounded(document, section, "batch_max_spans", 1,
                                 TRACE_CONFIG_MAX_BATCH_SPANS, options.batch_max_spans);
        !status) {
        return status.error();
    }
    if (const auto status =
            detail::read_bounded(document, section, "batch_queue_max_spans", 1,
                                 TRACE_CONFIG_MAX_QUEUE_SPANS, options.batch_queue_max_spans);
        !status) {
        return status.error();
    }
    if (const auto status =
            detail::read_bounded(document, section, "flush_interval_ms", 1,
                                 TRACE_CONFIG_MAX_FLUSH_INTERVAL_MS, options.flush_interval_ms);
        !status) {
        return status.error();
    }
    if (const auto status =
            detail::read_bounded(document, section, "connect_timeout_ms", 1,
                                 TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS, options.connect_timeout_ms);
        !status) {
        return status.error();
    }
    if (const auto status =
            detail::read_bounded(document, section, "request_timeout_ms", 1,
                                 TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS, options.request_timeout_ms);
        !status) {
        return status.error();
    }

    const auto valid = validate_trace_options(options);
    if (!valid) {
        return valid.error();
    }
    if (!options.enabled && !options.endpoint.empty()) {
        TINYRPC_LOG_WARN("trace.endpoint is set in [%s] but trace.enabled is false: spans stay off",
                         std::string(section).c_str());
    }
    return options;
}

// A resolved pipeline: the sampler every request consults, the exporter the finished spans
// go to, and the counters and drain of the batch decorator between them.
//
// Held by value next to the server or the client that uses it. Those two only borrow the
// two shared_ptrs out of it — `RpcServer::Options::sampler` / `::exporter` on the server,
// `set_trace_pipeline` on the client — so this object is what owns the queue, and
// destroying it delivers what it accepted.
//
// One pipeline can serve both ends of a process. The sampler is a function of the trace id
// and the sink does not care which side produced a record (SpanKind says so), so a program
// that both serves and calls can attach the same object twice.
class TracePipeline {
public:
    // A disabled pipeline: no sampler, no exporter, and every accessor reports "nothing".
    TracePipeline() = default;

    TracePipeline(std::shared_ptr<Sampler> sampler, std::shared_ptr<BatchExporter> batcher,
                  TraceOptions options)
        : options_(std::move(options)),
          sampler_(std::move(sampler)),
          batcher_(std::move(batcher)),
          exporter_(batcher_) {}

    bool enabled() const noexcept { return batcher_ != nullptr; }

    const TraceOptions& options() const noexcept { return options_; }

    // Null on a disabled pipeline, which is exactly what the server and the channel test
    // for to decide whether a request does any span work at all.
    const std::shared_ptr<Sampler>& sampler() const noexcept { return sampler_; }

    const std::shared_ptr<Exporter>& exporter() const noexcept { return exporter_; }

    // Waits until everything accepted so far has reached the sink. For a shutdown path
    // that wants the trace out before the process leaves, and for a test that would
    // otherwise wait out the flush interval.
    void flush() {
        if (batcher_ != nullptr) {
            batcher_->flush();
        }
    }

    // Spans the sink took, and spans the queue could not hold. Both stay zero on a
    // disabled pipeline, which is what makes "attached but silent" distinguishable from
    // "dropping everything" in a metrics scrape.
    std::uint64_t exported_span_count() const {
        return batcher_ != nullptr ? batcher_->exported_count() : 0;
    }

    std::uint64_t dropped_span_count() const {
        return batcher_ != nullptr ? batcher_->dropped_count() : 0;
    }

private:
    TraceOptions options_;
    std::shared_ptr<Sampler> sampler_;
    std::shared_ptr<BatchExporter> batcher_;
    std::shared_ptr<Exporter> exporter_;
};

// Builds the pipeline the options describe. `sink` replaces the OTLP/HTTP exporter, which
// is how a configured pipeline runs in a test with no collector behind it; it is still
// wrapped in the batch decorator, so batching, the counters and the drain behave exactly
// as they do in production.
//
// The sampler is picked from the two exact ends first: a ratio of 1 or 0 is the common
// case and both have a sampler that skips hashing the trace id, which is work on the
// reactor thread for a verdict that is already known.
inline Expected<TracePipeline> make_trace_pipeline(TraceOptions options,
                                                   std::shared_ptr<Exporter> sink = nullptr) {
    const auto valid = validate_trace_options(options);
    if (!valid) {
        return valid.error();
    }
    if (!options.enabled) {
        return TracePipeline{};
    }
    const auto endpoint = detail::split_endpoint(options.endpoint);
    if (!endpoint) {
        return endpoint.error();
    }
    if (sink == nullptr) {
        OtlpHttpExporter::Options sink_options;
        sink_options.path = options.path;
        sink_options.service_name = options.service_name;
        sink_options.client.connect_timeout_ms = options.connect_timeout_ms;
        sink_options.client.write_timeout_ms = options.request_timeout_ms;
        sink_options.client.read_timeout_ms = options.request_timeout_ms;
        sink = std::make_shared<OtlpHttpExporter>(endpoint.value().first, endpoint.value().second,
                                                  std::move(sink_options));
    }

    BatchExporter::Options batch;
    batch.max_batch = options.batch_max_spans;
    batch.max_queue = options.batch_queue_max_spans;
    batch.flush_interval_ms = options.flush_interval_ms;
    auto batcher = std::make_shared<BatchExporter>(std::move(sink), batch);

    std::shared_ptr<Sampler> sampler;
    if (options.sample_ratio >= 1.0) {
        sampler = std::make_shared<AlwaysOnSampler>();
    } else if (options.sample_ratio <= 0.0) {
        sampler = std::make_shared<NeverSampleSampler>();
    } else {
        sampler = std::make_shared<RatioSampler>(options.sample_ratio);
    }
    return TracePipeline(std::move(sampler), std::move(batcher), std::move(options));
}

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_CONFIG_HPP
