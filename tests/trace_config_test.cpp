// The `[trace]` section end to end: what the parser resolves out of an ini file, what it
// refuses, and the pipeline the resolved options build. Wiring tracing is one call, so the
// cases here are the decisions an operator can get wrong in one line of configuration.
#include "tinyrpc/trace/config.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::config::IniDocument;
using tinyrpc::trace::LineExporter;
using tinyrpc::trace::make_trace_pipeline;
using tinyrpc::trace::parse_trace_options;
using tinyrpc::trace::SpanRecord;
using tinyrpc::trace::TraceOptions;

IniDocument parse_document(const std::string& text) {
    auto document = IniDocument::parse(text);
    if (!document) {
        ADD_FAILURE() << "fixture ini failed to parse: " << tinyrpc::to_string(document.error());
        return IniDocument{};
    }
    return document.value();
}

// Parses a document whose only section is the one under test, so a case body is the
// section body and nothing else.
Expected<TraceOptions> parse_section(const std::string& body) {
    const IniDocument document = parse_document("[trace]\n" + body);
    return parse_trace_options(document);
}

void expect_error(const std::string& body, ErrorCode expected) {
    const auto options = parse_section(body);
    ASSERT_FALSE(options.has_value()) << "section should not parse:\n" << body;
    EXPECT_EQ(options.error(), expected) << tinyrpc::to_string(options.error());
}

SpanRecord sample_span(std::uint8_t fill) {
    SpanRecord span;
    span.trace_id.fill(fill);
    span.span_id = 0x1000 + fill;
    span.service = "echo";
    span.method = "ping";
    span.start_unix_ns = 1000;
    span.duration_ns = 200;
    return span;
}

TEST(TraceConfigTest, MissingSectionKeepsTracingOff) {
    const auto document = parse_document("[server]\nlisten = 0.0.0.0:9000\n");
    const auto options = parse_trace_options(document);
    ASSERT_TRUE(options.has_value()) << tinyrpc::to_string(options.error());

    EXPECT_FALSE(options.value().enabled);
    EXPECT_TRUE(options.value().endpoint.empty());
    EXPECT_EQ(options.value().service_name, "tinyrpc");
    EXPECT_EQ(options.value().path, "/v1/traces");
    EXPECT_DOUBLE_EQ(options.value().sample_ratio, 1.0);
    EXPECT_EQ(options.value().batch_max_spans, tinyrpc::TRACE_BATCH_MAX_SPANS);
    EXPECT_EQ(options.value().batch_queue_max_spans, tinyrpc::TRACE_BATCH_QUEUE_MAX_SPANS);
    EXPECT_EQ(options.value().flush_interval_ms, tinyrpc::TRACE_BATCH_FLUSH_INTERVAL_MS);
    EXPECT_EQ(options.value().connect_timeout_ms, tinyrpc::CLIENT_DEFAULT_CONNECT_TIMEOUT_MS);
    EXPECT_EQ(options.value().request_timeout_ms, tinyrpc::CLIENT_DEFAULT_REQUEST_TIMEOUT_MS);
}

TEST(TraceConfigTest, ReadsEveryDocumentedKey) {
    const auto options = parse_section(
        "enabled = true\n"
        "endpoint = 10.0.0.5:4318\n"
        "service_name = checkout-api\n"
        "path = /otlp/v1/traces\n"
        "sample_ratio = 0.25\n"
        "batch_max_spans = 64\n"
        "batch_queue_max_spans = 1024\n"
        "flush_interval_ms = 250\n"
        "connect_timeout_ms = 500\n"
        "request_timeout_ms = 1500\n");
    ASSERT_TRUE(options.has_value()) << tinyrpc::to_string(options.error());

    EXPECT_TRUE(options.value().enabled);
    EXPECT_EQ(options.value().endpoint, "10.0.0.5:4318");
    EXPECT_EQ(options.value().service_name, "checkout-api");
    EXPECT_EQ(options.value().path, "/otlp/v1/traces");
    EXPECT_DOUBLE_EQ(options.value().sample_ratio, 0.25);
    EXPECT_EQ(options.value().batch_max_spans, std::size_t{64});
    EXPECT_EQ(options.value().batch_queue_max_spans, std::size_t{1024});
    EXPECT_EQ(options.value().flush_interval_ms, 250U);
    EXPECT_EQ(options.value().connect_timeout_ms, 500U);
    EXPECT_EQ(options.value().request_timeout_ms, 1500U);
}

TEST(TraceConfigTest, RejectsEnabledWithoutEndpoint) {
    expect_error("enabled = true\n", ErrorCode::CONFIG_KEY_NOT_FOUND);
}

TEST(TraceConfigTest, RejectsEndpointWithoutPort) {
    expect_error("enabled = true\nendpoint = 127.0.0.1\n", ErrorCode::CONFIG_PARSE_ERROR);
    expect_error("enabled = true\nendpoint = :4318\n", ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TraceConfigTest, RejectsPortOutOfRange) {
    expect_error("enabled = true\nendpoint = 127.0.0.1:0\n", ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("enabled = true\nendpoint = 127.0.0.1:70000\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, RejectsMalformedPort) {
    expect_error("enabled = true\nendpoint = 127.0.0.1:43a8\n", ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TraceConfigTest, RejectsRatioOutsideUnitInterval) {
    expect_error("sample_ratio = 1.5\n", ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("sample_ratio = -0.1\n", ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    // Both spellings parse as doubles; a share of infinity is still not a share.
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nsample_ratio = inf\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nsample_ratio = nan\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, RejectsQueueSmallerThanBatch) {
    expect_error(
        "enabled = true\nendpoint = 127.0.0.1:4318\nbatch_max_spans = 512\n"
        "batch_queue_max_spans = 256\n",
        ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, RejectsZeroAndNegativeNumbers) {
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nflush_interval_ms = 0\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nconnect_timeout_ms = -1\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nbatch_max_spans = 0\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, RejectsUnreadableTypedValues) {
    expect_error("sample_ratio = half\n", ErrorCode::CONFIG_PARSE_ERROR);
    expect_error("enabled = maybe\n", ErrorCode::CONFIG_PARSE_ERROR);
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nflush_interval_ms = soon\n",
                 ErrorCode::CONFIG_PARSE_ERROR);
}

TEST(TraceConfigTest, RejectsServiceNameAndPathTheCollectorCannotTake) {
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\nservice_name =\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    expect_error("enabled = true\nendpoint = 127.0.0.1:4318\npath = v1/traces\n",
                 ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, DisabledOptionsBuildAnEmptyPipeline) {
    auto pipeline = make_trace_pipeline(TraceOptions{});
    ASSERT_TRUE(pipeline.has_value()) << tinyrpc::to_string(pipeline.error());

    EXPECT_FALSE(pipeline.value().enabled());
    EXPECT_EQ(pipeline.value().sampler(), nullptr);
    EXPECT_EQ(pipeline.value().exporter(), nullptr);
    EXPECT_EQ(pipeline.value().exported_span_count(), 0U);
    EXPECT_EQ(pipeline.value().dropped_span_count(), 0U);
    // A drain on a pipeline that never had a queue is a no-op, not a crash: a shutdown
    // path calls it without knowing whether tracing was switched on.
    pipeline.value().flush();
}

TEST(TraceConfigTest, BuildsPipelineAroundAnInjectedSink) {
    std::ostringstream out;
    TraceOptions options;
    options.enabled = true;
    options.endpoint = "127.0.0.1:4318";
    options.service_name = "checkout-api";
    options.batch_max_spans = 2;
    options.flush_interval_ms = 10'000;

    auto pipeline = make_trace_pipeline(options, std::make_shared<LineExporter>(out));
    ASSERT_TRUE(pipeline.has_value()) << tinyrpc::to_string(pipeline.error());
    ASSERT_TRUE(pipeline.value().enabled());
    ASSERT_NE(pipeline.value().sampler(), nullptr);
    ASSERT_NE(pipeline.value().exporter(), nullptr);

    pipeline.value().exporter()->export_span(sample_span(1));
    pipeline.value().exporter()->export_span(sample_span(2));
    pipeline.value().flush();

    EXPECT_EQ(pipeline.value().exported_span_count(), 2U);
    EXPECT_EQ(pipeline.value().dropped_span_count(), 0U);
    EXPECT_NE(out.str().find("service=echo"), std::string::npos) << out.str();
}

TEST(TraceConfigTest, ExactRatiosPickSamplersThatSkipTheHash) {
    const tinyrpc::codec::TraceId trace_id = tinyrpc::trace::new_trace_id();
    std::ostringstream out;

    TraceOptions keep_all;
    keep_all.enabled = true;
    keep_all.endpoint = "127.0.0.1:4318";
    auto kept = make_trace_pipeline(keep_all, std::make_shared<LineExporter>(out));
    ASSERT_TRUE(kept.has_value()) << tinyrpc::to_string(kept.error());
    ASSERT_NE(kept.value().sampler(), nullptr);
    EXPECT_TRUE(kept.value().sampler()->should_sample(trace_id));

    TraceOptions drop_all = keep_all;
    drop_all.sample_ratio = 0.0;
    auto dropped = make_trace_pipeline(drop_all, std::make_shared<LineExporter>(out));
    ASSERT_TRUE(dropped.has_value()) << tinyrpc::to_string(dropped.error());
    ASSERT_NE(dropped.value().sampler(), nullptr);
    EXPECT_FALSE(dropped.value().sampler()->should_sample(trace_id));
}

// An endpoint is host:port, and a v6 literal is all colons: the split has to survive both the
// bracketed form an operator writes and the bare one a resolver answers with.
TEST(TraceConfigTest, SplitsAnEndpointAroundAV6Literal) {
    const auto bracketed = tinyrpc::trace::detail::split_endpoint("[::1]:4318");
    ASSERT_TRUE(bracketed.has_value()) << tinyrpc::to_string(bracketed.error());
    EXPECT_EQ(bracketed.value().first, "[::1]");
    EXPECT_EQ(bracketed.value().second, 4318);

    const auto bare = tinyrpc::trace::detail::split_endpoint("::1:4318");
    ASSERT_TRUE(bare.has_value()) << tinyrpc::to_string(bare.error());
    EXPECT_EQ(bare.value().first, "::1");
    EXPECT_EQ(bare.value().second, 4318);

    // Still the same two refusals a v4 endpoint gets.
    EXPECT_EQ(tinyrpc::trace::detail::split_endpoint("[::1]").error(),
              ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(tinyrpc::trace::detail::split_endpoint("[::1]:0").error(),
              ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceConfigTest, RejectsHandBuiltOptionsThePipelineCannotHonour) {
    TraceOptions options;
    options.enabled = true;
    const auto without_endpoint = make_trace_pipeline(options);
    ASSERT_FALSE(without_endpoint.has_value());
    EXPECT_EQ(without_endpoint.error(), ErrorCode::CONFIG_KEY_NOT_FOUND);

    options.endpoint = "127.0.0.1:4318";
    options.sample_ratio = 2.0;
    const auto bad_ratio = make_trace_pipeline(options);
    ASSERT_FALSE(bad_ratio.has_value());
    EXPECT_EQ(bad_ratio.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

}  // namespace
