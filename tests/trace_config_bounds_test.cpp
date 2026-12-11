// Boundary checks for the resolved `[trace]` options: every bounded field has a
// lower and an upper limit, and both sides have to be refused before a pipeline
// is built from them.
#include "tinyrpc/trace/config.hpp"

#include <memory>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/trace/exporter.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::config::IniDocument;
using tinyrpc::trace::LineExporter;
using tinyrpc::trace::make_trace_pipeline;
using tinyrpc::trace::parse_trace_options;
using tinyrpc::trace::TraceOptions;
using tinyrpc::trace::validate_trace_options;

TraceOptions valid_options() {
    TraceOptions options;
    options.enabled = true;
    options.endpoint = "127.0.0.1:4318";
    options.service_name = "demo";
    options.path = "/v1/traces";
    options.sample_ratio = 0.5;
    return options;
}

Expected<TraceOptions> parse_section(const std::string& body) {
    const auto document = IniDocument::parse("[trace]\n" + body);
    if (!document) {
        ADD_FAILURE() << "fixture ini failed to parse: " << tinyrpc::to_string(document.error());
        return document.error();
    }
    return parse_trace_options(document.value());
}

TEST(TraceOptionsBoundsTest, AcceptsAFullyPopulatedConfiguration) {
    EXPECT_TRUE(validate_trace_options(valid_options()).has_value());
}

TEST(TraceOptionsBoundsTest, RejectsABatchSizeOutsideItsLimits) {
    TraceOptions options = valid_options();
    options.batch_max_spans = 0;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.batch_max_spans = tinyrpc::TRACE_CONFIG_MAX_BATCH_SPANS + 1;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceOptionsBoundsTest, RejectsAQueueOutsideTheBatchLimits) {
    TraceOptions options = valid_options();
    options.batch_max_spans = 16;
    options.batch_queue_max_spans = 8;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.batch_queue_max_spans = tinyrpc::TRACE_CONFIG_MAX_QUEUE_SPANS + 1;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceOptionsBoundsTest, RejectsZeroAndOversizedTimeouts) {
    TraceOptions options = valid_options();
    options.flush_interval_ms = 0;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.flush_interval_ms = tinyrpc::TRACE_CONFIG_MAX_FLUSH_INTERVAL_MS + 1;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.connect_timeout_ms = 0;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.connect_timeout_ms = tinyrpc::TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS + 1;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.request_timeout_ms = 0;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);

    options = valid_options();
    options.request_timeout_ms = tinyrpc::TRACE_CONFIG_MAX_HTTP_TIMEOUT_MS + 1;
    EXPECT_EQ(validate_trace_options(options).error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(TraceOptionsParseTest, RefusesEveryBoundedKeyAtBothEnds) {
    const std::string prefix =
        "enabled = true\nendpoint = 127.0.0.1:4318\nservice_name = demo\npath = /v1/traces\n";

    const std::string zero_keys[] = {"batch_max_spans = 0", "batch_queue_max_spans = 0",
                                     "flush_interval_ms = 0", "connect_timeout_ms = 0",
                                     "request_timeout_ms = 0"};
    for (const std::string& key : zero_keys) {
        const auto options = parse_section(prefix + key + "\n");
        ASSERT_FALSE(options.has_value()) << key;
        EXPECT_EQ(options.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE) << key;
    }

    const std::string huge_keys[] = {
        "batch_max_spans = 1000000000", "batch_queue_max_spans = 1000000000",
        "flush_interval_ms = 1000000000", "connect_timeout_ms = 1000000000",
        "request_timeout_ms = 1000000000"};
    for (const std::string& key : huge_keys) {
        const auto options = parse_section(prefix + key + "\n");
        ASSERT_FALSE(options.has_value()) << key;
        EXPECT_EQ(options.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE) << key;
    }
}

TEST(TraceOptionsParseTest, KeepsTheDefaultsWhenTheSectionIsAbsent) {
    const auto document = IniDocument::parse("[server]\nport = 1\n");
    ASSERT_TRUE(document.has_value());
    const auto options = parse_trace_options(document.value());
    ASSERT_TRUE(options.has_value());
    EXPECT_FALSE(options->enabled);
}

TEST(TraceOptionsParseTest, WarnsButAcceptsAnEndpointWithoutEnabled) {
    const auto options = parse_section("enabled = false\nendpoint = 127.0.0.1:4318\n");
    ASSERT_TRUE(options.has_value()) << tinyrpc::to_string(options.error());
    EXPECT_FALSE(options->enabled);
    EXPECT_EQ(options->endpoint, "127.0.0.1:4318");
}

TEST(TracePipelineTest, BuildsTheDefaultOtlpSinkWhenNoneIsInjected) {
    const auto pipeline = make_trace_pipeline(valid_options());
    ASSERT_TRUE(pipeline.has_value()) << tinyrpc::to_string(pipeline.error());
    EXPECT_TRUE(pipeline->enabled());
    EXPECT_NE(pipeline->sampler(), nullptr);
}

TEST(TracePipelineTest, BuildsARatioSamplerForAFractionalRate) {
    std::ostringstream out;
    auto sink = std::make_shared<LineExporter>(out);
    const auto pipeline = make_trace_pipeline(valid_options(), sink);
    ASSERT_TRUE(pipeline.has_value());
    EXPECT_TRUE(pipeline->enabled());
    EXPECT_NE(pipeline->sampler(), nullptr);
}

TEST(TracePipelineTest, ReturnsADisabledPipelineWhenTracingIsOff) {
    TraceOptions options = valid_options();
    options.enabled = false;
    const auto pipeline = make_trace_pipeline(options);
    ASSERT_TRUE(pipeline.has_value());
    EXPECT_FALSE(pipeline->enabled());
    EXPECT_EQ(pipeline->sampler(), nullptr);
}

TEST(TracePipelineTest, PropagatesTheValidationFailure) {
    TraceOptions options = valid_options();
    options.path = "v1/traces";
    const auto pipeline = make_trace_pipeline(options);
    ASSERT_FALSE(pipeline.has_value());
    EXPECT_EQ(pipeline.error(), ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

}  // namespace
