#include "tinyrpc/trace/otlp_exporter.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/trace/batch_exporter.hpp"
#include "tinyrpc/trace/span.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::codec::RpcStatus;
using tinyrpc::codec::TraceId;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::trace::encode_otlp_json;
using tinyrpc::trace::OtlpHttpExporter;
using tinyrpc::trace::OtlpHttpExporterOptions;
using tinyrpc::trace::SpanKind;
using tinyrpc::trace::SpanRecord;
namespace codes = tinyrpc::http::codes;

// A collector stand-in: one route on a loopback HTTP server, and whatever the test wants
// to record about the request it received.
class Collector {
public:
    explicit Collector(std::function<HttpResponse(const HttpRequest&)> handler) {
        if (!reactor_.open().has_value()) {
            return;
        }
        (void)server_.route(HttpMethod::POST, "/v1/traces", std::move(handler));
        started_ = server_.start("127.0.0.1", 0).has_value();
        if (started_) {
            loop_ = std::thread([this] { (void)reactor_.run(); });
        }
    }

    ~Collector() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    Collector(const Collector&) = delete;
    Collector& operator=(const Collector&) = delete;

    bool ok() const noexcept { return started_; }

    std::uint16_t port() const noexcept { return server_.port(); }

private:
    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    std::thread loop_;
    bool started_ = false;
};

SpanRecord make_span(std::uint64_t span_id, std::uint8_t trace_byte, SpanKind kind) {
    SpanRecord record;
    record.trace_id = TraceId{};
    record.trace_id.fill(trace_byte);
    record.span_id = span_id;
    record.service = "Echo";
    record.method = "Call";
    record.kind = kind;
    record.start_unix_ns = 1'700'000'000'000'000'000ULL;
    record.duration_ns = 42;
    return record;
}

std::string hex_trace_id(std::uint8_t byte) {
    std::string hex;
    hex.reserve(2 * tinyrpc::RPC_TRACE_ID_SIZE);
    const char* digits = "0123456789abcdef";
    for (std::size_t index = 0; index < tinyrpc::RPC_TRACE_ID_SIZE; ++index) {
        hex += digits[byte >> 4];
        hex += digits[byte & 0x0F];
    }
    return hex;
}

// The field names, the hex ids, the string encoded timestamps and the kind/status enums
// are what a collector parses; a mismatch here is a trace that silently never shows up.
TEST(OtlpEncodingTest, EmitsTheFieldsACollectorParses) {
    std::vector<SpanRecord> spans;
    SpanRecord serving = make_span(0x0123456789ABCDEFULL, 0xAB, SpanKind::SERVER);
    serving.status = RpcStatus::OK;
    spans.push_back(serving);

    SpanRecord calling = make_span(0x01, 0xCD, SpanKind::CLIENT);
    calling.status = RpcStatus::DEADLINE_EXCEEDED;
    calling.peer = "echo-a";
    spans.push_back(calling);

    const std::string body = encode_otlp_json(spans, "tinyrpc-test");

    EXPECT_NE(body.find(R"({"key":"service.name","value":{"stringValue":"tinyrpc-test"}})"),
              std::string::npos)
        << body;
    EXPECT_NE(body.find("\"traceId\":\"" + hex_trace_id(0xAB) + "\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"traceId\":\"" + hex_trace_id(0xCD) + "\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"spanId\":\"0123456789abcdef\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"spanId\":\"0000000000000001\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"name\":\"Echo/Call\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"kind\":2"), std::string::npos) << body;
    EXPECT_NE(body.find("\"kind\":3"), std::string::npos) << body;
    // int64 fields are quoted: an epoch nanosecond does not survive a JSON double.
    EXPECT_NE(body.find("\"startTimeUnixNano\":\"1700000000000000000\""), std::string::npos)
        << body;
    EXPECT_NE(body.find("\"endTimeUnixNano\":\"1700000000000000042\""), std::string::npos) << body;
    EXPECT_NE(body.find("\"status\":{\"code\":1}"), std::string::npos) << body;
    EXPECT_NE(body.find("\"status\":{\"code\":2}"), std::string::npos) << body;
    EXPECT_NE(body.find("\"rpc.system\""), std::string::npos) << body;
    // Only the client span named a backend.
    EXPECT_EQ(body.find("\"peer.name\""), body.rfind("\"peer.name\"")) << body;
    EXPECT_NE(body.find("\"peer.name\",\"value\":{\"stringValue\":\"echo-a\"}"), std::string::npos)
        << body;
}

// The project has no JSON writer to lean on, so the escaping is ours to get right: a
// service name with a quote in it must not break the document.
TEST(OtlpEncodingTest, EscapesStringsThatWouldBreakTheDocument) {
    SpanRecord record = make_span(1, 0x11, SpanKind::SERVER);
    record.service = "Quo\"te\\Slash";
    record.method = "New\nline";

    const std::string body = encode_otlp_json({record}, "tinyrpc");
    EXPECT_NE(body.find("\"name\":\"Quo\\\"te\\\\Slash/New\\nline\""), std::string::npos) << body;
}

// The whole point of the sink: one POST per batch, and the spans count as exported when
// the collector answers with 2xx.
TEST(OtlpExporterTest, PostsOneRequestPerBatchAndCountsIt) {
    std::mutex mutex;
    std::string received;
    std::size_t requests = 0;
    Collector collector([&](const HttpRequest& request) {
        std::lock_guard<std::mutex> lock(mutex);
        received = request.body;
        ++requests;
        HttpResponse response;
        response.status = codes::OK;
        return response;
    });
    ASSERT_TRUE(collector.ok());

    OtlpHttpExporter exporter("127.0.0.1", collector.port());
    exporter.export_batch(
        {make_span(1, 0x22, SpanKind::SERVER), make_span(2, 0x22, SpanKind::SERVER)});

    {
        std::lock_guard<std::mutex> lock(mutex);
        EXPECT_EQ(requests, 1U);
        EXPECT_NE(received.find("\"kind\":2"), std::string::npos) << received;
        EXPECT_NE(received.find("\"spanId\":\"0000000000000002\""), std::string::npos) << received;
    }
    EXPECT_EQ(exporter.exported_span_count(), 2U);
    EXPECT_EQ(exporter.failed_batch_count(), 0U);
}

TEST(OtlpExporterTest, PostsASingleSpanThroughTheSamePath) {
    std::mutex mutex;
    std::size_t requests = 0;
    Collector collector([&](const HttpRequest&) {
        std::lock_guard<std::mutex> lock(mutex);
        ++requests;
        HttpResponse response;
        response.status = codes::OK;
        return response;
    });
    ASSERT_TRUE(collector.ok());

    OtlpHttpExporter exporter("127.0.0.1", collector.port());
    exporter.export_span(make_span(7, 0x33, SpanKind::CLIENT));

    {
        std::lock_guard<std::mutex> lock(mutex);
        EXPECT_EQ(requests, 1U);
    }
    EXPECT_EQ(exporter.exported_span_count(), 1U);
}

// A collector that answers with an error is a failed batch, and the status is kept so the
// operator can tell "rejected" from "unreachable".
TEST(OtlpExporterTest, CountsANonSuccessAnswerAsAFailure) {
    Collector collector([](const HttpRequest&) {
        HttpResponse response;
        response.status = codes::SERVICE_UNAVAILABLE;
        return response;
    });
    ASSERT_TRUE(collector.ok());

    OtlpHttpExporter exporter("127.0.0.1", collector.port());
    exporter.export_batch({make_span(1, 0x44, SpanKind::SERVER)});

    EXPECT_EQ(exporter.exported_span_count(), 0U);
    EXPECT_EQ(exporter.failed_batch_count(), 1U);
    EXPECT_EQ(exporter.last_status(), 503);
}

// Nothing listening: no exception, no retry inside the exporter, just a counted failure.
// Retrying belongs to whoever owns the queue, which already bounds it.
TEST(OtlpExporterTest, CountsAnUnreachableCollectorWithoutThrowing) {
    OtlpHttpExporter exporter("127.0.0.1", 1);
    exporter.export_batch({make_span(1, 0x55, SpanKind::SERVER)});

    EXPECT_EQ(exporter.exported_span_count(), 0U);
    EXPECT_EQ(exporter.failed_batch_count(), 1U);
    EXPECT_EQ(exporter.last_status(), 0);
}

// Behind BatchExporter is where it is meant to run, so the pairing has to work end to end:
// the request arrives on the exporter's thread, not on the caller's.
TEST(OtlpExporterTest, WorksAsTheSinkOfABatchExporter) {
    std::mutex mutex;
    std::size_t requests = 0;
    std::size_t spans = 0;
    Collector collector([&](const HttpRequest& request) {
        std::lock_guard<std::mutex> lock(mutex);
        ++requests;
        // Counting the span ids is the cheap way to see how many spans the batch carried
        // without parsing the document the sink just built.
        for (std::size_t at = request.body.find("\"spanId\""); at != std::string::npos;
             at = request.body.find("\"spanId\"", at + 1)) {
            ++spans;
        }
        HttpResponse response;
        response.status = codes::OK;
        return response;
    });
    ASSERT_TRUE(collector.ok());

    auto sink = std::make_shared<OtlpHttpExporter>("127.0.0.1", collector.port());
    tinyrpc::trace::BatchExporterOptions options;
    options.max_batch = 8;
    options.max_queue = 32;
    options.flush_interval_ms = 5;
    tinyrpc::trace::BatchExporter exporter(sink, options);

    exporter.export_span(make_span(1, 0x66, SpanKind::SERVER));
    exporter.export_span(make_span(2, 0x66, SpanKind::SERVER));
    exporter.flush();

    {
        std::lock_guard<std::mutex> lock(mutex);
        // How many requests the two spans arrive in is a property of the flush
        // timer, not of the pairing: a 5 ms tick can lift the first span before
        // the second is queued, and that is two well formed requests rather than
        // one. What has to hold is that each span arrives exactly once.
        EXPECT_GE(requests, 1U);
        EXPECT_LE(requests, 2U);
        EXPECT_EQ(spans, 2U);
    }
    EXPECT_EQ(sink->exported_span_count(), 2U);
}

// A collector draws the tree from the parent link, so a record without it is a root whether
// or not it had one.
TEST(OtlpEncodingTest, EmitsTheParentOnlyWhenThereIsOne) {
    tinyrpc::trace::SpanRecord child;
    child.trace_id.fill(0x11);
    child.span_id = 0x0102030405060708ULL;
    child.parent_span_id = 0x1112131415161718ULL;
    child.service = "Echo";
    child.method = "Call";

    const std::string with_parent = encode_otlp_json({child}, "tinyrpc-test");
    EXPECT_NE(with_parent.find(R"("parentSpanId":"1112131415161718")"), std::string::npos)
        << with_parent;

    child.parent_span_id = 0;
    const std::string root = encode_otlp_json({child}, "tinyrpc-test");
    EXPECT_EQ(root.find("parentSpanId"), std::string::npos)
        << "a root names no parent rather than a parent of zero";
}

}  // namespace
