#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::metrics::Registry;

TEST(MetricsRegistryTest, CountsAndGaugesWithLabelsReachTheirSeries) {
    Registry registry;
    ASSERT_TRUE(
        registry.add_counter("requests_total", "requests", {{"path", "/a"}}, 3).has_value());
    const auto counter =
        registry.series("requests_total", "requests", Registry::Type::Counter, {{"path", "/a"}});
    ASSERT_TRUE(counter.has_value());
    EXPECT_EQ(counter.value()->counter(), 3U);
    // The pointer is the lock free handle the request path uses.
    counter.value()->add(2);
    EXPECT_EQ(registry.counter("requests_total"), 0U);

    ASSERT_TRUE(registry.set_gauge("queue_depth", "depth", {{"queue", "io"}}, 2.5).has_value());
    const auto gauge =
        registry.series("queue_depth", "depth", Registry::Type::Gauge, {{"queue", "io"}});
    ASSERT_TRUE(gauge.has_value());
    EXPECT_DOUBLE_EQ(gauge.value()->gauge(), 2.5);
    EXPECT_DOUBLE_EQ(registry.gauge("queue_depth"), 0.0);
}

TEST(MetricsRegistryTest, HistogramsTreatNonPositiveValuesAsZero) {
    Registry registry;
    ASSERT_TRUE(registry.observe_histogram("latency_seconds", "latency", -1.0).has_value());
    ASSERT_TRUE(registry.observe_histogram("latency_seconds", "latency", 0.0).has_value());
    const auto series = registry.series("latency_seconds", "latency", Registry::Type::Histogram);
    ASSERT_TRUE(series.has_value());
    EXPECT_EQ(series.value()->count(), 2U);
    EXPECT_EQ(series.value()->bucket(0), 2U);
    EXPECT_EQ(series.value()->sum_nanoseconds(), 0U);
}

TEST(MetricsRegistryTest, RejectsNamesAndLabelsThatWouldBreakTheFormat) {
    Registry registry;
    EXPECT_EQ(registry.series("", "help", Registry::Type::Counter).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(registry.series("1leading_digit", "help", Registry::Type::Counter).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(registry.series("has-dash", "help", Registry::Type::Counter).error(),
              ErrorCode::INVALID_ARGUMENT);
    const std::string too_long(tinyrpc::METRICS_MAX_NAME_LENGTH + 1, 'a');
    EXPECT_EQ(registry.series(too_long, "help", Registry::Type::Counter).error(),
              ErrorCode::INVALID_ARGUMENT);
    // A colon is legal in a metric name but not in a label name.
    EXPECT_EQ(registry.series("ok_name", "help", Registry::Type::Counter, {{"a:b", "1"}}).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(registry.series("ok_name", "help", Registry::Type::Counter, {{"1bad", "1"}}).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(registry.series("ok_name", "help", Registry::Type::Counter, {{"", "1"}}).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(registry.series("ok_name", "help", Registry::Type::Counter, {{"a", "1"}, {"a", "2"}})
                  .error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(MetricsRegistryTest, RejectsTooManyLabels) {
    Registry registry;
    const auto too_many = registry.series("family", "help", Registry::Type::Counter,
                                          {{"l0", "v"},
                                           {"l1", "v"},
                                           {"l2", "v"},
                                           {"l3", "v"},
                                           {"l4", "v"},
                                           {"l5", "v"},
                                           {"l6", "v"},
                                           {"l7", "v"},
                                           {"l8", "v"},
                                           {"l9", "v"},
                                           {"l10", "v"},
                                           {"l11", "v"},
                                           {"l12", "v"},
                                           {"l13", "v"},
                                           {"l14", "v"},
                                           {"l15", "v"},
                                           {"l16", "v"}});
    ASSERT_FALSE(too_many.has_value());
    EXPECT_EQ(too_many.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(MetricsRegistryTest, RejectsATypeChangeOnAnExistingSeries) {
    Registry registry;
    ASSERT_TRUE(registry.add_counter("family", "help").has_value());
    EXPECT_EQ(registry.series("family", "help", Registry::Type::Gauge).error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(MetricsRegistryTest, IgnoresAZeroDelta) {
    Registry registry;
    ASSERT_TRUE(registry.add_counter("idle_total", "help", {}, 0).has_value());
    EXPECT_EQ(registry.size(), 0U);
    EXPECT_EQ(registry.counter("idle_total"), 0U);
}

TEST(MetricsRegistryTest, RendersEveryTypeAndEscapesLabelValues) {
    Registry registry;
    ASSERT_TRUE(registry.add_counter("requests_total", "requests").has_value());
    ASSERT_TRUE(
        registry
            .add_counter("requests_total", "requests", {{"path", "/quote\"back\\slash\nline"}}, 1)
            .has_value());
    ASSERT_TRUE(registry.set_gauge("temperature", "", 21.5).has_value());
    ASSERT_TRUE(registry.observe_histogram("latency_seconds", "latency", 0.0025).has_value());

    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("# HELP requests_total requests\n"), std::string::npos);
    EXPECT_NE(rendered.find("# TYPE requests_total counter\n"), std::string::npos);
    EXPECT_NE(rendered.find("path=\"/quote\\\"back\\\\slash\\nline\""), std::string::npos);
    EXPECT_NE(rendered.find("# TYPE temperature gauge\n"), std::string::npos);
    EXPECT_NE(rendered.find("temperature 21.5\n"), std::string::npos);
    EXPECT_NE(rendered.find("# TYPE latency_seconds histogram\n"), std::string::npos);
    EXPECT_NE(rendered.find("latency_seconds_bucket{le=\"+Inf\"} 1\n"), std::string::npos);
    EXPECT_NE(rendered.find("latency_seconds_sum 0.0025\n"), std::string::npos);
    EXPECT_NE(rendered.find("latency_seconds_count 1\n"), std::string::npos);
    // An empty help falls back to the name so the family header stays valid.
    EXPECT_NE(rendered.find("# HELP temperature temperature\n"), std::string::npos);
}

TEST(MetricsRegistryTest, RendersHistogramBucketsCumulatively) {
    Registry registry;
    ASSERT_TRUE(
        registry.observe_histogram("rpc_seconds", "rpc", {{"method", "echo"}}, 0.05).has_value());
    ASSERT_TRUE(
        registry.observe_histogram("rpc_seconds", "rpc", {{"method", "echo"}}, 60.0).has_value());
    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("rpc_seconds_bucket{method=\"echo\",le=\"+Inf\"} 2\n"),
              std::string::npos);
    EXPECT_NE(rendered.find("rpc_seconds_count{method=\"echo\"} 2\n"), std::string::npos);
}

}  // namespace
