#ifndef TINYRPC_TRACE_OTLP_EXPORTER_HPP
#define TINYRPC_TRACE_OTLP_EXPORTER_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/internal/json_text.hpp"

namespace tinyrpc::trace {

namespace detail {

inline void append_lower_hex(std::string& out, const std::uint8_t* bytes, std::size_t count) {
    char pair[3];
    for (std::size_t index = 0; index < count; ++index) {
        std::snprintf(pair, sizeof(pair), "%02x", bytes[index]);
        out += pair;
    }
}

inline void append_attribute(std::string& out, std::string_view key, std::string_view value) {
    out += R"({"key":")";
    out += key;
    out += R"(","value":{"stringValue":")";
    ::tinyrpc::util::internal::json_text::append_escaped(out, value);
    out += R"("}})";
}

// OTLP span kinds: 0 unspecified, 1 internal, 2 server, 3 client.
inline const char* otlp_kind(SpanKind kind) noexcept {
    return kind == SpanKind::CLIENT ? "3" : "2";
}

// OTLP status codes: 0 unset, 1 ok, 2 error. Anything that is not OK is an error, which
// is the only distinction the wire has room for — the specific code stays in the log line
// and in the metrics status label.
inline const char* otlp_status(codec::RpcStatus status) noexcept {
    return status == codec::RpcStatus::OK ? "1" : "2";
}

}  // namespace detail

// Encodes finished spans as an OTLP/JSON ExportTraceServiceRequest body.
//
// Hand-written rather than generated: the message this framework produces is four levels
// deep and uses a handful of fields, so a protobuf dependency (or a JSON DOM round trip)
// would cost more than the emitter. The shape follows the OTLP specification's JSON
// mapping — camelCase field names, ids as lowercase hex, int64 timestamps as strings —
// because a collector parses it with the same protobuf message either way.
//
// Free function so the encoding can be checked against the specification without a
// collector or a socket in the test.
namespace detail {

// An id as the specification spells it: eight bytes, big endian, lowercase hex.
inline void append_span_id(std::string& out, std::uint64_t id) {
    std::uint8_t bytes[8];
    for (std::size_t index = 0; index < sizeof(bytes); ++index) {
        bytes[index] = static_cast<std::uint8_t>((id >> (8 * (7 - index))) & 0xFFU);
    }
    append_lower_hex(out, bytes, sizeof(bytes));
}

}  // namespace detail

inline std::string encode_otlp_json(const std::vector<SpanRecord>& spans,
                                    std::string_view service_name) {
    std::string out;
    out.reserve(256 + spans.size() * 512);
    out += R"({"resourceSpans":[{"resource":{"attributes":[)";
    detail::append_attribute(out, "service.name", service_name);
    out += R"(]},"scopeSpans":[{"scope":{"name":"tinyrpc"},"spans":[)";

    for (std::size_t index = 0; index < spans.size(); ++index) {
        const SpanRecord& span = spans[index];
        if (index != 0) {
            out += ',';
        }
        out += R"({"traceId":")";
        detail::append_lower_hex(out, span.trace_id.data(), span.trace_id.size());
        out += R"(","spanId":")";
        detail::append_span_id(out, span.span_id);
        // Omitted for a root: an empty parentSpanId says the same thing, and a parent of
        // zero would name an id no collector has, which reads as a broken trace.
        if (span.parent_span_id != 0) {
            out += R"(","parentSpanId":")";
            detail::append_span_id(out, span.parent_span_id);
        }
        out += R"(","name":")";
        // service.method is the name a collector groups by, the way it does for gRPC.
        ::tinyrpc::util::internal::json_text::append_escaped(out, span.service);
        out += '/';
        ::tinyrpc::util::internal::json_text::append_escaped(out, span.method);
        out += R"(","kind":)";
        out += detail::otlp_kind(span.kind);
        out += R"(,"startTimeUnixNano":)";
        ::tinyrpc::util::internal::json_text::append_uint64_as_string(out, span.start_unix_ns);
        out += R"(,"endTimeUnixNano":)";
        ::tinyrpc::util::internal::json_text::append_uint64_as_string(
            out, span.start_unix_ns + span.duration_ns);
        out += R"(,"status":{"code":)";
        out += detail::otlp_status(span.status);
        out += R"(},"attributes":[)";
        detail::append_attribute(out, "rpc.system", "tinyrpc");
        out += ',';
        detail::append_attribute(out, "rpc.service", span.service);
        out += ',';
        detail::append_attribute(out, "rpc.method", span.method);
        if (!span.peer.empty()) {
            out += ',';
            detail::append_attribute(out, "peer.name", span.peer);
        }
        out += "]}";
    }

    out += "]}]}]}";
    return out;
}

// Composition knobs for the OTLP sink.
struct OtlpHttpExporterOptions {
    // Collector path. OTLP over HTTP puts the signal in the path, not in the body.
    std::string path = "/v1/traces";
    // resource attribute the collector files these spans under; the thing an operator
    // searches for first, so it is configurable rather than hard-coded to the project name.
    std::string service_name = "tinyrpc";
    http::HttpClientOptions client{};
};

// Posts spans to an OTLP/HTTP collector, one request per batch.
//
// Blocking on purpose: `http::HttpClient` is a synchronous client, and this class is meant
// to sit behind BatchExporter, where the calling thread is the exporter's own and blocking
// it is exactly what the layering is for. Attaching it directly to a server or a channel
// would put a network round trip in a reactor thread.
//
// A failed delivery is counted, never retried and never thrown. Spans are diagnostics:
// a collector that is down should cost a counter, and the next batch carries the next
// spans — retrying would only grow a queue that BatchExporter already bounds.
class OtlpHttpExporter final : public Exporter {
public:
    using Options = OtlpHttpExporterOptions;

    OtlpHttpExporter(std::string host, std::uint16_t port, Options options = {})
        : client_(std::move(host), port, options.client),
          path_(std::move(options.path)),
          service_name_(std::move(options.service_name)) {}

    void export_span(const SpanRecord& span) override {
        export_batch(std::vector<SpanRecord>{span});
    }

    void export_batch(const std::vector<SpanRecord>& spans) override {
        if (spans.empty()) {
            return;
        }
        const std::string body = encode_otlp_json(spans, service_name_);
        const auto response = client_.post(path_, body, "application/json");
        if (!response) {
            failed_batches_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (response.value().status >= 200 && response.value().status < 300) {
            exported_spans_.fetch_add(spans.size(), std::memory_order_relaxed);
            return;
        }
        failed_batches_.fetch_add(1, std::memory_order_relaxed);
        last_status_.store(response.value().status, std::memory_order_relaxed);
    }

    // Spans the collector accepted. Lock free so a metrics scrape or a test can read it
    // while the exporter thread is inside a request.
    std::uint64_t exported_span_count() const noexcept {
        return exported_spans_.load(std::memory_order_relaxed);
    }

    // Batches that did not make it: no answer, or an answer that was not 2xx.
    std::uint64_t failed_batch_count() const noexcept {
        return failed_batches_.load(std::memory_order_relaxed);
    }

    // Status of the last refused batch, zero when the failure was at the transport level.
    int last_status() const noexcept { return last_status_.load(std::memory_order_relaxed); }

    const std::string& path() const noexcept { return path_; }

private:
    http::HttpClient client_;
    std::string path_;
    std::string service_name_;
    std::atomic<std::uint64_t> exported_spans_{0};
    std::atomic<std::uint64_t> failed_batches_{0};
    std::atomic<int> last_status_{0};
};

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_OTLP_EXPORTER_HPP
