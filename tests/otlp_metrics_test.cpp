// OTLP metric push: the JSON a collector parses, the counters the exporter keeps, and the
// loop that makes a Prometheus scrape unnecessary.
#include "tinyrpc/metrics/otlp_pusher.hpp"

#include <atomic>
// IWYU sees the chrono declarations arrive through <thread>'s internal header and would drop
// this one; the test names std::chrono directly, so the include stays.
#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::http::HttpStatus;
using tinyrpc::metrics::encode_otlp_metrics_json;
using tinyrpc::metrics::kDefaultHistogramBounds;
using tinyrpc::metrics::OtlpMetricsExporter;
using tinyrpc::metrics::OtlpMetricsPusher;
using tinyrpc::metrics::Registry;
namespace codes = tinyrpc::http::codes;

constexpr std::uint64_t START_NS = 1'700'000'000'000'000'000ULL;
constexpr std::uint64_t ONE_SECOND_NS = 1'000'000'000ULL;

// A counter shaped like the one the server publishes, so the encoding is checked against a
// series that exists rather than against a shape invented for the test.
Registry::Sample make_counter(std::uint64_t value) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_requests_total";
    sample.help = "requests by method";
    sample.type = Registry::Type::Counter;
    sample.labels.emplace_back("service", "EchoSvc");
    sample.labels.emplace_back("method", "Echo");
    sample.counter = value;
    return sample;
}

Registry::Sample make_gauge(double value) {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_connections";
    sample.help = "open connections";
    sample.type = Registry::Type::Gauge;
    sample.gauge = value;
    return sample;
}

Registry::Sample make_histogram() {
    Registry::Sample sample;
    sample.name = "tinyrpc_rpc_handler_seconds";
    sample.help = "handler latency";
    sample.type = Registry::Type::Histogram;
    sample.labels.emplace_back("endpoint", "127.0.0.1:9100");
    // Two observations in the first bucket, one in the second, one above the largest bound.
    sample.buckets[0] = 2;
    sample.buckets[1] = 1;
    sample.buckets[sample.buckets.size() - 1] = 1;
    sample.count = 4;
    sample.sum_nanoseconds = 12'500;
    return sample;
}

bool wait_for(const std::function<bool()>& predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return predicate();
}

// A collector that answers whatever status the test wants and keeps the last body it was sent.
class FakeCollector {
public:
    FakeCollector() {
        if (!reactor_.open().has_value()) {
            return;
        }
        (void)server_.route(HttpMethod::POST, "/v1/metrics", [this](const HttpRequest& request) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                last_body_ = request.body;
                request_count_ += 1;
            }
            HttpResponse response;
            response.content_type = "application/json";
            response.status =
                HttpStatus{status_.load(), HttpResponse::reason_phrase(status_.load())};
            response.body = "{}";
            return response;
        });
        if (!server_.start("127.0.0.1", 0).has_value()) {
            return;
        }
        loop_ = std::thread([this] { (void)reactor_.run(); });
        port_ = server_.port();
    }

    ~FakeCollector() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    FakeCollector(const FakeCollector&) = delete;
    FakeCollector& operator=(const FakeCollector&) = delete;

    void set_status(int status) { status_.store(status); }

    std::uint16_t port() const { return port_; }

    std::string last_body() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_body_;
    }

    std::uint64_t request_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return request_count_;
    }

private:
    DefaultReactor reactor_;
    HttpServer server_{reactor_};
    mutable std::mutex mutex_;
    std::string last_body_;
    std::uint64_t request_count_ = 0;
    std::atomic<int> status_{200};
    std::thread loop_;
    std::uint16_t port_ = 0;
};

TEST(OtlpMetricsEncoderTest, CopiesLabelsAndValuesOutOfTheRegistry) {
    Registry registry;
    ASSERT_TRUE(registry
                    .add_counter("tinyrpc_rpc_requests_total", "requests by method",
                                 {{"service", "EchoSvc"}, {"method", "Echo"}}, 7)
                    .has_value());
    ASSERT_TRUE(registry.set_gauge("tinyrpc_rpc_connections", "open connections", 3.5).has_value());
    ASSERT_TRUE(registry
                    .observe_histogram("tinyrpc_rpc_handler_seconds", "handler latency",
                                       {{"endpoint", "127.0.0.1:9100"}}, 0.000002)
                    .has_value());

    const std::vector<Registry::Sample> samples = registry.snapshot();
    ASSERT_EQ(samples.size(), 3U);

    // The snapshot comes out in the registry's own order, which is the map's: by family name.
    const auto find_sample = [&samples](std::string_view name) -> const Registry::Sample* {
        for (const Registry::Sample& candidate : samples) {
            if (candidate.name == name) {
                return &candidate;
            }
        }
        return nullptr;
    };

    const Registry::Sample* counter = find_sample("tinyrpc_rpc_requests_total");
    ASSERT_NE(counter, nullptr);
    EXPECT_EQ(counter->help, "requests by method");
    EXPECT_EQ(counter->type, Registry::Type::Counter);
    ASSERT_EQ(counter->labels.size(), 2U);
    EXPECT_EQ(counter->labels[0].first, "method");
    EXPECT_EQ(counter->labels[0].second, "Echo");
    EXPECT_EQ(counter->labels[1].first, "service");
    EXPECT_EQ(counter->labels[1].second, "EchoSvc");
    EXPECT_EQ(counter->counter, 7U);

    const Registry::Sample* gauge = find_sample("tinyrpc_rpc_connections");
    ASSERT_NE(gauge, nullptr);
    EXPECT_DOUBLE_EQ(gauge->gauge, 3.5);

    const Registry::Sample* histogram = find_sample("tinyrpc_rpc_handler_seconds");
    ASSERT_NE(histogram, nullptr);
    EXPECT_EQ(histogram->type, Registry::Type::Histogram);
    EXPECT_EQ(histogram->count, 1U);
    EXPECT_EQ(histogram->sum_nanoseconds, 2000U);
    // Buckets come out the way the registry stores them: one raw count per bound, plus the
    // overflow bucket last. 2us lands past the 1us bound, so the first bucket stays empty --
    // which is the layout OTLP wants, and the reason the encoder does not sum them again.
    EXPECT_EQ(histogram->buckets[0], 0U);
    EXPECT_EQ(histogram->buckets[1], 1U);
    EXPECT_EQ(histogram->buckets.size(), kDefaultHistogramBounds.size() + 1);
}

TEST(OtlpMetricsEncoderTest, EncodesACounterAsACumulativeMonotonicSum) {
    const std::string body =
        encode_otlp_metrics_json({make_counter(7)}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"("name":"tinyrpc_rpc_requests_total")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("description":"requests by method")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("unit":"1")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("sum":{"dataPoints":[{)"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("aggregationTemporality":2)"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("isMonotonic":true)"), std::string::npos) << body;
    // A counter travels as asInt so it stays exact past 2^53.
    EXPECT_NE(body.find(R"("asInt":"7")"), std::string::npos) << body;
    EXPECT_EQ(body.find("asDouble"), std::string::npos) << body;
    // Timestamps and counts are int64 fields, which OTLP/JSON carries as strings.
    EXPECT_NE(body.find(R"("startTimeUnixNano":"1700000000000000000")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("timeUnixNano":"1700000001000000000")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"({"key":"service.name","value":{"stringValue":"checkout"}})"),
              std::string::npos)
        << body;
    EXPECT_NE(body.find(R"({"key":"service","value":{"stringValue":"EchoSvc"}})"),
              std::string::npos)
        << body;
}

TEST(OtlpMetricsEncoderTest, EncodesAGaugeAsADouble) {
    const std::string body =
        encode_otlp_metrics_json({make_gauge(2.5)}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"("name":"tinyrpc_rpc_connections")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("gauge":{"dataPoints":[{)"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("asDouble":2.5)"), std::string::npos) << body;
    EXPECT_EQ(body.find("aggregationTemporality"), std::string::npos) << body;
    EXPECT_EQ(body.find("isMonotonic"), std::string::npos) << body;
}

TEST(OtlpMetricsEncoderTest, EncodesAHistogramWithEveryBucketAndEveryBound) {
    const Registry::Sample sample = make_histogram();
    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"("unit":"s")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("histogram":{"dataPoints":[{)"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("aggregationTemporality":2)"), std::string::npos) << body;

    // Four observations over 12.5 microseconds, in seconds.
    EXPECT_NE(body.find(R"("count":"4")"), std::string::npos) << body;
    EXPECT_NE(body.find(R"("sum":1.25e-05)"), std::string::npos) << body;

    // One bucket count per bound plus the overflow, and one explicit bound fewer.
    EXPECT_NE(body.find(R"("bucketCounts":["2","1","0")"), std::string::npos) << body;
    const std::size_t bounds = body.find(R"("explicitBounds":[)");
    ASSERT_NE(bounds, std::string::npos) << body;
    EXPECT_NE(body.find(R"("explicitBounds":[1e-06,2.5e-06)"), std::string::npos) << body;

    std::size_t commas = 0;
    for (std::size_t index = bounds; index < body.size(); ++index) {
        if (body[index] == ']') {
            break;
        }
        if (body[index] == ',') {
            ++commas;
        }
    }
    EXPECT_EQ(commas + 1, kDefaultHistogramBounds.size());
}

TEST(OtlpMetricsEncoderTest, EscapesAValueThatWouldOtherwiseBreakTheBody) {
    Registry::Sample sample = make_counter(1);
    sample.labels.clear();
    sample.labels.emplace_back("peer", std::string("quote\"back\\slash\nnewline\x01"
                                                   "control"));
    const std::string body =
        encode_otlp_metrics_json({sample}, "checkout", START_NS, START_NS + ONE_SECOND_NS);
    EXPECT_NE(body.find(R"(quote\"back\\slash)"), std::string::npos) << body;
    EXPECT_NE(body.find(R"(\nnewline\u0001control)"), std::string::npos) << body;
    EXPECT_EQ(body.find('\n'), std::string::npos) << body;
}

TEST(OtlpMetricsPushTest, PostsTheSnapshotAndCountsWhatTheCollectorTook) {
    FakeCollector collector;
    ASSERT_NE(collector.port(), 0U);

    Registry registry;
    ASSERT_TRUE(registry
                    .add_counter("tinyrpc_rpc_requests_total", "requests by method",
                                 {{"method", "Echo"}}, 3)
                    .has_value());
    OtlpMetricsExporter exporter("127.0.0.1", collector.port(), registry);

    const Expected<int> status = exporter.push();
    ASSERT_TRUE(status.has_value()) << std::string(tinyrpc::to_string(status.error()));
    EXPECT_EQ(status.value(), 200);
    EXPECT_EQ(exporter.pushed_snapshot_count(), 1U);
    EXPECT_EQ(exporter.pushed_sample_count(), 1U);
    EXPECT_EQ(exporter.failed_push_count(), 0U);
    EXPECT_EQ(exporter.last_sample_count(), 1U);
    EXPECT_EQ(exporter.last_status(), 200);
    EXPECT_NE(collector.last_body().find(R"("asInt":"3")"), std::string::npos)
        << collector.last_body();
}

TEST(OtlpMetricsPushTest, CountsARefusalAndKeepsTheStatus) {
    FakeCollector collector;
    collector.set_status(503);

    Registry registry;
    OtlpMetricsExporter exporter("127.0.0.1", collector.port(), registry);
    const Expected<int> status = exporter.push();
    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error(), ErrorCode::IO_ERROR);
    EXPECT_EQ(exporter.pushed_snapshot_count(), 0U);
    EXPECT_EQ(exporter.failed_push_count(), 1U);
    EXPECT_EQ(exporter.last_status(), 503);
}

TEST(OtlpMetricsPushTest, CountsATransportFailureWithoutAStatus) {
    // A port that was bound and released: nothing is listening on it, which is what a
    // collector that is not there looks like.
    std::uint16_t closed_port = 0;
    {
        FakeCollector collector;
        closed_port = collector.port();
    }

    Registry registry;
    OtlpMetricsExporter exporter("127.0.0.1", closed_port, registry);
    const Expected<int> status = exporter.push();
    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(exporter.failed_push_count(), 1U);
    EXPECT_EQ(exporter.last_status(), 0);
}

TEST(OtlpMetricsPushTest, PushesOnItsOwnScheduleAndStopsWhenAsked) {
    FakeCollector collector;
    Registry registry;
    ASSERT_TRUE(registry.set_gauge("tinyrpc_rpc_connections", "open connections", 1.0).has_value());
    auto exporter = std::make_shared<OtlpMetricsExporter>("127.0.0.1", collector.port(), registry);

    OtlpMetricsPusher pusher(exporter, 50);
    EXPECT_EQ(pusher.interval_ms(), 50U);
    EXPECT_FALSE(pusher.running());
    pusher.start();
    EXPECT_TRUE(pusher.running());

    EXPECT_TRUE(wait_for([&exporter] { return exporter->pushed_snapshot_count() >= 2; },
                         std::chrono::seconds(5)))
        << "pushes so far: " << exporter->pushed_snapshot_count();

    pusher.stop();
    EXPECT_FALSE(pusher.running());
    // The collector saw as many requests as the exporter counted, which is what proves the
    // loop is posting rather than merely ticking.
    EXPECT_GE(collector.request_count(), 2U);
    EXPECT_GE(exporter->pushed_snapshot_count(), 2U);
    EXPECT_NE(collector.last_body().find(R"("name":"tinyrpc_rpc_connections")"), std::string::npos);
    // A second stop is a no-op rather than a second join.
    pusher.stop();
}

TEST(OtlpMetricsPushTest, StartingTwiceLeavesOneLoop) {
    FakeCollector collector;
    Registry registry;
    auto exporter = std::make_shared<OtlpMetricsExporter>("127.0.0.1", collector.port(), registry);
    OtlpMetricsPusher pusher(exporter, 20);
    pusher.start();
    pusher.start();
    EXPECT_TRUE(wait_for([&exporter] { return exporter->pushed_snapshot_count() >= 1; },
                         std::chrono::seconds(5)));
    pusher.stop();
    const std::uint64_t before = collector.request_count();
    // Nothing keeps posting after stop(), which is the observable half of "one loop".
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_EQ(collector.request_count(), before);
}

}  // namespace