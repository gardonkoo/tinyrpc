#ifndef TINYRPC_TRACE_EXPORTER_HPP
#define TINYRPC_TRACE_EXPORTER_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <ostream>
#include <string>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/trace/span.hpp"

namespace tinyrpc::trace {

// Receives the spans the sampler kept.
//
// export_span is called on the reactor thread that finished the request, right after
// the answer was queued. An implementation must therefore not block: a slow sink would
// stall every connection that reactor serves, which is the same rule the handlers live
// by. Buffering, batching and the network write belong on the exporter's own thread,
// not here — BatchExporter in batch_exporter.hpp is that arrangement, and a sink
// written to be batched only has to implement export_batch.
class Exporter {
public:
    Exporter(const Exporter&) = delete;
    Exporter& operator=(const Exporter&) = delete;

    virtual ~Exporter() = default;

    virtual void export_span(const SpanRecord& span) = 0;

    // Several spans in one call, for a sink that pays a fixed cost per delivery: an
    // HTTP request, a write, a lock. Called off the reactor by BatchExporter, so blocking
    // here is allowed and expected; the default keeps exporters that only implement
    // export_span working.
    virtual void export_batch(const std::vector<SpanRecord>& spans) {
        for (const SpanRecord& span : spans) {
            export_span(span);
        }
    }

protected:
    Exporter() = default;
};

// One line per span on a stream: enough to pipe into a collector, a log file or a
// test, without pulling a serialization format into the core library.
//
// Thread safe, because every reactor exports into the same stream. Not flushed per
// line: a stream that has to reach a reader promptly is the caller's business
// (std::endl semantics), and flushing per span would put a write syscall in the
// reactor thread.
class LineExporter final : public Exporter {
public:
    explicit LineExporter(std::ostream& out) : out_(out) {}

    void export_span(const SpanRecord& span) override {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string line;
        line.reserve(192);
        line += "trace=";
        append_hex(line, span.trace_id.data(), span.trace_id.size());
        line += " span=";
        append_hex_span(line, span.span_id);
        line += " service=";
        line += span.service;
        line += " method=";
        line += span.method;
        line += " status=";
        line += status_label(span.status);
        line += " kind=";
        line += span.kind == SpanKind::CLIENT ? "client" : "server";
        if (!span.peer.empty()) {
            line += " peer=";
            line += span.peer;
        }
        line += " start_unix_ns=";
        line += std::to_string(span.start_unix_ns);
        line += " duration_ns=";
        line += std::to_string(span.duration_ns);
        out_ << line << '\n';
        exported_.fetch_add(1, std::memory_order_relaxed);
    }

    // Reads are lock free on purpose: a caller polling the counter must not take the
    // lock the exporting reactor threads queue on.
    std::uint64_t exported_count() const noexcept {
        return exported_.load(std::memory_order_relaxed);
    }

private:
    static void append_hex(std::string& out, const std::uint8_t* bytes, std::size_t count) {
        char pair[3];
        for (std::size_t index = 0; index < count; ++index) {
            std::snprintf(pair, sizeof(pair), "%02x", bytes[index]);
            out += pair;
        }
    }

    static void append_hex_span(std::string& out, std::uint64_t span_id) {
        char buffer[24];
        std::snprintf(buffer, sizeof(buffer), "%016llx", static_cast<unsigned long long>(span_id));
        out += buffer;
    }

    // The same names the metrics use, so a log line, a span and a counter can be
    // read side by side.
    static const char* status_label(codec::RpcStatus status) noexcept {
        switch (status) {
            case codec::RpcStatus::OK:
                return "ok";
            case codec::RpcStatus::INVALID_REQUEST:
                return "invalid_request";
            case codec::RpcStatus::SERVICE_NOT_FOUND:
                return "service_not_found";
            case codec::RpcStatus::METHOD_NOT_FOUND:
                return "method_not_found";
            case codec::RpcStatus::DEADLINE_EXCEEDED:
                return "deadline_exceeded";
            case codec::RpcStatus::OVERLOADED:
                return "overloaded";
            case codec::RpcStatus::INTERNAL_ERROR:
                return "internal_error";
            case codec::RpcStatus::NOT_SUPPORTED:
                return "not_supported";
            case codec::RpcStatus::CANCELLED:
                return "cancelled";
            case codec::RpcStatus::UNAUTHENTICATED:
                return "unauthenticated";
            case codec::RpcStatus::PERMISSION_DENIED:
                return "permission_denied";
            case codec::RpcStatus::RESOURCE_EXHAUSTED:
                return "resource_exhausted";
        }
        return "unknown";
    }

    std::ostream& out_;
    mutable std::mutex mutex_;
    std::atomic<std::uint64_t> exported_{0};
};

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_EXPORTER_HPP
