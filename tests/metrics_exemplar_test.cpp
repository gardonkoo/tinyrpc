// Exemplars: the trace ids a measurement carries, how the registry keeps them per bucket, and
// the JSON a collector reads them from.
#include "tinyrpc/metrics/exemplar.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/metrics/otlp_pusher.hpp"
#include "tinyrpc/metrics/registry.hpp"

namespace {

using tinyrpc::metrics::encode_otlp_metrics_json;
using tinyrpc::metrics::Exemplar;
using tinyrpc::metrics::Registry;
using tinyrpc::metrics::TraceContext;

constexpr std::uint64_t START_NS = 1'700'000'000'000'000'000ULL;
constexpr std::uint64_t ONE_SECOND_NS = 1'000'000'000ULL;

// A context whose trace id runs upward from `first_byte`, so two of them differ in every byte
// and a test that mixes them up cannot pass by coincidence.
TraceContext context_with(std::uint64_t span_id, std::uint8_t first_byte) {
    TraceContext context;
    context.span_id = span_id;
    for (std::size_t index = 0; index < context.trace_id.size(); ++index) {
        context.trace_id[index] = static_cast<std::uint8_t>(first_byte + index);
    }
    return context;
}

bool holds_span_id(const std::vector<Exemplar>& exemplars, std::uint64_t span_id) {
    for (const Exemplar& exemplar : exemplars) {
        if (exemplar.context.span_id == span_id) {
            return true;
        }
    }
    return false;
}

Exemplar exemplar_with(std::uint64_t span_id, std::uint8_t first_byte, std::uint64_t time_ns) {
    Exemplar exemplar;
    exemplar.context = context_with(span_id, first_byte);
    exemplar.time_unix_ns = time_ns;
    return exemplar;
}

}  // namespace

TEST(MetricsExemplarTest, AContextNeedsBothIds) {
    EXPECT_FALSE(TraceContext{}.valid());
    TraceContext span_only;
    span_only.span_id = 7;  // trace id stays all zero
    EXPECT_FALSE(span_only.valid()) << "an all zero trace id is what 'no trace' looks like";
    const TraceContext trace_only = context_with(0, 1);
    EXPECT_FALSE(trace_only.valid()) << "a zero span id is what 'no span' looks like";
    EXPECT_TRUE(context_with(7, 1).valid());
}

TEST(MetricsExemplarTest, ACounterKeepsTheContextOfTheRequestThatMovedIt) {
    Registry registry;
    ASSERT_TRUE(
        registry.add_counter("tinyrpc_rpc_requests_total", "requests", {{"method", "Echo"}}, 1)
            .has_value());
    // The labeled series is reachable through a snapshot only with its labels, so the handle is
    // what a caller on the request path keeps; resolve it the same way the server does.
    const auto series = registry.series("tinyrpc_rpc_requests_total", "requests",
                                        Registry::Type::Counter, {{"method", "Echo"}});
    ASSERT_TRUE(series.has_value());
    series.value()->add(2, context_with(11, 2));

    EXPECT_EQ(series.value()->counter(), 3U);
    const std::vector<Exemplar> exemplars = series.value()->exemplars();
    ASSERT_EQ(exemplars.size(), 1U);
    EXPECT_EQ(exemplars[0].context.span_id, 11U);
    // The increment this call made, not the running total of 3 it produced: the data point the
    // exemplar hangs off already carries the total, and a total drawn on a rate chart lands
    // nowhere near the line. 2 versus 3 keeps the two tellable apart.
    EXPECT_EQ(exemplars[0].delta, 2U);
    EXPECT_GT(exemplars[0].time_unix_ns, 0U);
}

TEST(MetricsExemplarTest, AHistogramKeepsOneExemplarPerBucket) {
    Registry registry;
    const auto series =
        registry.series("tinyrpc_rpc_handler_seconds", "latency", Registry::Type::Histogram, {});
    ASSERT_TRUE(series.has_value());
    series.value()->observe(0.001, context_with(1, 10));
    series.value()->observe(1.5, context_with(2, 20));

    const std::vector<Exemplar> both = series.value()->exemplars();
    // Two observations in two different buckets, so neither replaces the other.
    ASSERT_EQ(both.size(), 2U);
    EXPECT_TRUE(holds_span_id(both, 1));
    EXPECT_TRUE(holds_span_id(both, 2));

    // 900us is inside the same bucket 1ms is the upper bound of, which is the bucket the first
    // observation holds: a fast request in a *different* bucket must not disturb it either, but
    // this one has to land somewhere the replacement shows.
    series.value()->observe(0.0009, context_with(3, 30));
    const std::vector<Exemplar> after = series.value()->exemplars();
    ASSERT_EQ(after.size(), 2U);
    EXPECT_TRUE(holds_span_id(after, 2));
    EXPECT_TRUE(holds_span_id(after, 3));
    EXPECT_FALSE(holds_span_id(after, 1));

    EXPECT_EQ(series.value()->count(), 3U);
}

TEST(MetricsExemplarTest, AZeroContextRecordsTheMeasurementButNoExemplar) {
    Registry registry;
    const auto series =
        registry.series("tinyrpc_rpc_handler_seconds", "latency", Registry::Type::Histogram, {});
    ASSERT_TRUE(series.has_value());
    ASSERT_TRUE(
        registry.observe_histogram("tinyrpc_rpc_handler_seconds", "latency", 0.01).has_value());
    series.value()->observe(0.02, TraceContext{});

    // The observation counts -- an untraced request is still a request -- and nothing is stored
    // that would open a trace the collector never received.
    EXPECT_EQ(series.value()->count(), 2U);
    EXPECT_TRUE(series.value()->exemplars().empty());
}

TEST(MetricsExemplarTest, AGaugeKeepsItsNewestContext) {
    Registry registry;
    const auto series =
        registry.series("tinyrpc_rpc_active_streams", "streams", Registry::Type::Gauge, {});
    ASSERT_TRUE(series.has_value());
    series.value()->set(4.0, context_with(1, 1));
    series.value()->set(5.0, context_with(2, 2));

    EXPECT_DOUBLE_EQ(series.value()->gauge(), 5.0);
    const std::vector<Exemplar> exemplars = series.value()->exemplars();
    ASSERT_EQ(exemplars.size(), 1U);
    EXPECT_EQ(exemplars[0].context.span_id, 2U);
    EXPECT_DOUBLE_EQ(exemplars[0].value, 5.0);
}

TEST(MetricsExemplarTest, AMeasurementOfTheWrongShapeForItsSeriesCarriesNoExemplar) {
    // `add` on a histogram and `set` on a counter are legal calls that move a field the encoder
    // never reads for that type. Attaching an exemplar to one would publish an `asDouble: 0` on
    // a histogram, or an `asInt` on a gauge: a link that resolves to the wrong value, which is
    // worse than a bucket with no link.
    Registry registry;
    const auto histogram =
        registry.series("tinyrpc_rpc_handler_seconds", "latency", Registry::Type::Histogram, {});
    const auto counter =
        registry.series("tinyrpc_rpc_requests_total", "requests", Registry::Type::Counter, {});
    ASSERT_TRUE(histogram.has_value());
    ASSERT_TRUE(counter.has_value());

    histogram.value()->add(1, context_with(1, 1));
    histogram.value()->set(2.0, context_with(2, 2));
    counter.value()->observe(0.5, context_with(3, 3));

    EXPECT_TRUE(histogram.value()->exemplars().empty());
    EXPECT_TRUE(counter.value()->exemplars().empty());
}

TEST(MetricsExemplarTest, ASnapshotCopiesTheExemplarsOutOfTheRegistry) {
    Registry registry;
    ASSERT_TRUE(registry
                    .observe_histogram("tinyrpc_rpc_handler_seconds", "latency",
                                       {{"method", "Echo"}}, 0.003)
                    .has_value());
    const auto series = registry.series("tinyrpc_rpc_handler_seconds", "latency",
                                        Registry::Type::Histogram, {{"method", "Echo"}});
    ASSERT_TRUE(series.has_value());
    series.value()->observe(0.004, context_with(9, 3));

    const std::vector<Registry::Sample> samples = registry.snapshot();
    ASSERT_EQ(samples.size(), 1U);
    ASSERT_EQ(samples[0].exemplars.size(), 1U);
    EXPECT_EQ(samples[0].exemplars[0].context.span_id, 9U);
    EXPECT_DOUBLE_EQ(samples[0].exemplars[0].value, 0.004);
}

TEST(MetricsExemplarTest, ThePrometheusRendererStaysWithoutExemplars) {
    // Exemplars are an OpenMetrics feature; the text this registry renders is Prometheus 0.0.4,
    // where the same syntax would be a comment and the ids would leak a trace id into a scrape.
    Registry registry;
    const auto series =
        registry.series("tinyrpc_rpc_handler_seconds", "latency", Registry::Type::Histogram, {});
    ASSERT_TRUE(series.has_value());
    series.value()->observe(0.002, context_with(1, 1));

    const std::string text = registry.render();
    EXPECT_EQ(text.find("trace_id"), std::string::npos) << text;
    EXPECT_EQ(text.find("span_id"), std::string::npos) << text;
}

TEST(MetricsExemplarEncoderTest, WritesACountersExemplarAsAnIntWithHexIds) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_requests_total";
    sample.help = "requests";
    sample.type = Registry::Type::Counter;
    sample.counter = 7;
    Exemplar exemplar = exemplar_with(1, 1, START_NS);
    exemplar.delta = 1;  // one request, while the point's own total is 7
    sample.exemplars.push_back(exemplar);

    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"("exemplars":[{"timeUnixNano":"1700000000000000000")"), std::string::npos)
        << body;
    // The exemplar carries the one event, the point carries the total: a test that only looked
    // for an asInt would pass with either number in it.
    EXPECT_NE(body.find(R"("asInt":"1")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("asInt":"7")"), std::string::npos) << body;
    // ids as lowercase hex, big endian: the spelling the trace exporter uses, because a
    // collector decodes both with the same protobuf message.
    EXPECT_NE(body.find(R"("spanId":"0000000000000001")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("traceId":"0102030405060708090a0b0c0d0e0f10")"), std::string::npos)
        << body;
}

TEST(MetricsExemplarEncoderTest, WritesAHistogramsExemplarAsADoubleInSeconds) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_handler_seconds";
    sample.help = "latency";
    sample.type = Registry::Type::Histogram;
    sample.count = 3;
    Exemplar exemplar = exemplar_with(0x0102030405060708ULL, 0x10, START_NS + ONE_SECOND_NS);
    exemplar.value = 0.001;
    sample.exemplars.push_back(exemplar);

    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"("asDouble":0.001)"), std::string::npos) << body;
    // The span id is written as the field is on the wire, most significant byte first: an id
    // written the other way round would decode into a different span.
    EXPECT_NE(body.find(R"("spanId":"0102030405060708")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("traceId":"101112131415161718191a1b1c1d1e1f")"), std::string::npos)
        << body;
}

TEST(MetricsExemplarEncoderTest, OmitsTheFieldWhenNothingTracedProducedThePoint) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_requests_total";
    sample.help = "requests";
    sample.type = Registry::Type::Counter;
    sample.counter = 7;

    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_EQ(body.find("exemplars"), std::string::npos) << body;
}

TEST(MetricsExemplarEncoderTest, SeparatesTwoExemplarsOfOnePointWithAComma) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_handler_seconds";
    sample.help = "latency";
    sample.type = Registry::Type::Histogram;
    sample.count = 2;
    Exemplar fast = exemplar_with(1, 1, START_NS);
    fast.value = 0.001;
    Exemplar slow = exemplar_with(2, 2, START_NS);
    slow.value = 1.5;
    sample.exemplars.push_back(fast);
    sample.exemplars.push_back(slow);

    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"(},{"timeUnixNano":)"), std::string::npos) << body;

    // Three timestamps in one data point: one for the point and one per exemplar, which is what
    // makes the comma between them the only separator that can go missing.
    std::size_t timestamps = 0;
    for (std::size_t at = body.find(R"("timeUnixNano")"); at != std::string::npos;
         at = body.find(R"("timeUnixNano")", at + 1)) {
        ++timestamps;
    }
    EXPECT_EQ(timestamps, 3U) << body;
}