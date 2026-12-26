// One line per span for every application status: the exporter is the only
// consumer of the status label table that a test can reach directly.
#include "tinyrpc/trace/exporter.hpp"

#include <sstream>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/trace/span.hpp"

namespace {

using tinyrpc::codec::RpcStatus;
using tinyrpc::trace::LineExporter;
using tinyrpc::trace::SpanRecord;

SpanRecord make_span(std::string service, std::string method, RpcStatus status) {
    SpanRecord span;
    span.trace_id = tinyrpc::codec::TraceId{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    span.span_id = 0x2a;
    span.service = std::move(service);
    span.method = std::move(method);
    span.status = status;
    span.start_unix_ns = 1700000000000000000ULL;
    span.duration_ns = 42;
    return span;
}

TEST(TraceExporterLabelTest, NamesEveryStatus) {
    std::ostringstream out;
    LineExporter exporter(out);

    const std::pair<RpcStatus, const char*> cases[] = {
        {RpcStatus::OK, "ok"},
        {RpcStatus::INVALID_REQUEST, "invalid_request"},
        {RpcStatus::SERVICE_NOT_FOUND, "service_not_found"},
        {RpcStatus::METHOD_NOT_FOUND, "method_not_found"},
        {RpcStatus::DEADLINE_EXCEEDED, "deadline_exceeded"},
        {RpcStatus::OVERLOADED, "overloaded"},
        {RpcStatus::RESOURCE_EXHAUSTED, "resource_exhausted"},
        {RpcStatus::INTERNAL_ERROR, "internal_error"},
        {RpcStatus::NOT_SUPPORTED, "not_supported"},
        {RpcStatus::CANCELLED, "cancelled"},
    };

    for (const auto& [status, label] : cases) {
        exporter.export_span(make_span("demo", "Echo", status));
        EXPECT_NE(out.str().find(std::string("status=") + label), std::string::npos) << label;
    }
    EXPECT_EQ(exporter.exported_count(), 10U);
}

TEST(TraceExporterLabelTest, DistinguishesClientSpansAndNamesThePeer) {
    std::ostringstream out;
    LineExporter exporter(out);

    SpanRecord server = make_span("demo", "Echo", RpcStatus::OK);
    SpanRecord client = make_span("demo", "Echo", RpcStatus::OK);
    client.kind = tinyrpc::trace::SpanKind::CLIENT;
    client.peer = "10.0.0.1:5000";

    exporter.export_span(server);
    exporter.export_span(client);

    const std::string line = out.str();
    EXPECT_NE(line.find("kind=server"), std::string::npos);
    EXPECT_NE(line.find("kind=client"), std::string::npos);
    EXPECT_NE(line.find("peer=10.0.0.1:5000"), std::string::npos);
    // A server span has no peer, so no peer field is written for it.
    EXPECT_EQ(line.find("peer="), line.rfind("peer="));
    EXPECT_EQ(exporter.exported_count(), 2U);
}

}  // namespace
