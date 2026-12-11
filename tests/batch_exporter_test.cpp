#include "tinyrpc/trace/batch_exporter.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/span.hpp"

namespace {

using tinyrpc::codec::TraceId;
using tinyrpc::trace::BatchExporter;
using tinyrpc::trace::BatchExporterOptions;
using tinyrpc::trace::SpanRecord;

// Sink that records the shape of what it was handed — how many calls, how many spans per
// call — and can park the worker inside itself so a test can look at the queue behind a
// call that has not returned.
class RecordingSink final : public tinyrpc::trace::Exporter {
public:
    void export_span(const SpanRecord& span) override {
        export_batch(std::vector<SpanRecord>{span});
    }

    void export_batch(const std::vector<SpanRecord>& spans) override {
        std::unique_lock<std::mutex> lock(mutex_);
        batches_.push_back(spans.size());
        spans_ += spans.size();
        entered_.notify_all();
        if (block_) {
            // Bounded on purpose: a test that forgets to release must fail rather than
            // leave the worker parked and hang the whole binary.
            released_cv_.wait_for(lock, std::chrono::milliseconds(5000),
                                  [this] { return released_; });
        }
    }

    // Makes every later call into the sink wait until release().
    void block() {
        std::lock_guard<std::mutex> lock(mutex_);
        block_ = true;
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        released_cv_.notify_all();
    }

    // Bounded wait for the worker to have reached the sink n times.
    bool wait_for_calls(std::size_t expected) {
        std::unique_lock<std::mutex> lock(mutex_);
        return entered_.wait_for(lock, std::chrono::milliseconds(2000),
                                 [this, expected] { return batches_.size() >= expected; });
    }

    // Bounded wait for the worker to have handed over n spans, however many calls that
    // took: the grouping is the worker's business, the total is the contract.
    bool wait_for_spans(std::size_t expected) {
        std::unique_lock<std::mutex> lock(mutex_);
        return entered_.wait_for(lock, std::chrono::milliseconds(2000),
                                 [this, expected] { return spans_ >= expected; });
    }

    std::size_t call_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return batches_.size();
    }

    std::size_t span_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return spans_;
    }

    std::size_t largest_batch() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t largest = 0;
        for (std::size_t size : batches_) {
            largest = size > largest ? size : largest;
        }
        return largest;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable entered_;
    std::condition_variable released_cv_;
    std::vector<std::size_t> batches_;
    std::size_t spans_ = 0;
    bool block_ = false;
    bool released_ = false;
};

SpanRecord make_span(std::uint64_t span_id) {
    SpanRecord record;
    record.trace_id = TraceId{};
    record.trace_id[0] = 0x5A;
    record.span_id = span_id;
    record.service = "Echo";
    record.method = "Call";
    return record;
}

// Spans that queue up behind a sink call leave in one batch, which is the whole point:
// the sink pays its per-delivery cost once. The first batch fills (which is what wakes
// the worker) and parks it inside the sink, so the queue behind it is guaranteed to hold
// a full batch instead of depending on how the wakeups interleave with the pushes.
TEST(BatchExporterTest, GroupsWhatQueuedBehindTheSinkIntoOneBatch) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 4;
    options.max_queue = 64;
    options.flush_interval_ms = 60000;
    BatchExporter exporter(sink, options);

    sink->block();
    for (std::uint64_t index = 0; index < options.max_batch; ++index) {
        exporter.export_span(make_span(index + 1));
    }
    ASSERT_TRUE(sink->wait_for_calls(1));

    for (std::uint64_t index = 0; index < options.max_batch; ++index) {
        exporter.export_span(make_span(options.max_batch + index + 1));
    }

    sink->release();
    exporter.flush();

    EXPECT_EQ(sink->span_count(), 2 * options.max_batch);
    EXPECT_EQ(sink->largest_batch(), options.max_batch);
    EXPECT_EQ(exporter.exported_count(), 2 * options.max_batch);
}

// In an idle process the queue never fills, so the interval is the only thing that gets
// a span out. Without it a trace would sit in memory until the next busy minute.
TEST(BatchExporterTest, DeliversAPartialBatchWhenTheIntervalElapses) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 64;
    options.max_queue = 64;
    options.flush_interval_ms = 5;
    BatchExporter exporter(sink, options);

    exporter.export_span(make_span(1));

    ASSERT_TRUE(sink->wait_for_calls(1));
    EXPECT_EQ(sink->span_count(), 1U);
    EXPECT_EQ(sink->largest_batch(), 1U);
}

// flush() is what a shutdown path uses: everything accepted so far reaches the sink
// without waiting for the interval to expire.
TEST(BatchExporterTest, FlushDeliversWithoutWaitingForTheInterval) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 64;
    options.max_queue = 64;
    options.flush_interval_ms = 60000;
    BatchExporter exporter(sink, options);

    for (std::uint64_t index = 0; index < 3; ++index) {
        exporter.export_span(make_span(index + 1));
    }

    exporter.flush();

    // flush() signals the worker and returns, so the delivery can still be in flight on
    // the sink's thread; the interval is a minute, so anything that arrives inside this
    // bound arrived because of the flush and not because the timer expired. How the
    // worker grouped the three depends on when it woke, so only the totals are asserted.
    EXPECT_TRUE(sink->wait_for_spans(3));
    EXPECT_EQ(sink->span_count(), 3U);
    EXPECT_LE(sink->call_count(), 3U);
    EXPECT_LE(sink->largest_batch(), 3U);
    EXPECT_EQ(exporter.exported_count(), 3U);
    EXPECT_EQ(exporter.dropped_count(), 0U);
}

// A sink that stops keeping up must cost a counter, not a stalled reactor and not
// unbounded memory: the queue is bounded and the overflow is dropped.
TEST(BatchExporterTest, DropsInsteadOfBlockingWhenTheQueueIsFull) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 1;
    options.max_queue = 2;
    options.flush_interval_ms = 60000;
    BatchExporter exporter(sink, options);

    // Park the worker inside the sink, so what the queue holds afterwards is only what
    // the test pushed.
    sink->block();
    exporter.export_span(make_span(1));
    ASSERT_TRUE(sink->wait_for_calls(1));

    for (std::uint64_t index = 0; index < 10; ++index) {
        exporter.export_span(make_span(index + 2));
    }
    EXPECT_EQ(exporter.dropped_count(), 8U);

    sink->release();
    exporter.flush();

    // Two spans waited in the queue and one was in the sink; the eight dropped ones are
    // gone rather than delivered late.
    EXPECT_EQ(exporter.exported_count(), 3U);
    EXPECT_EQ(sink->span_count(), 3U);
    EXPECT_EQ(exporter.dropped_count(), 8U);
}

// Destroying the exporter drains it: spans accepted before shutdown are the ones an
// operator is most likely to want, since they are the last thing before the failure.
TEST(BatchExporterTest, DrainsWhatItAcceptedBeforeStopping) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 64;
    options.max_queue = 64;
    options.flush_interval_ms = 60000;

    {
        BatchExporter exporter(sink, options);
        for (std::uint64_t index = 0; index < 5; ++index) {
            exporter.export_span(make_span(index + 1));
        }
    }

    EXPECT_EQ(sink->span_count(), 5U);
    // How the worker groups them is a timing detail: it may wake between pushes,
    // so only the totals are contractual.
    EXPECT_GE(sink->largest_batch(), 1U);
    EXPECT_LE(sink->largest_batch(), 5U);
}

// The defaults come from constants.hpp, so the queue bound an operator reasons about is
// the one the header documents.
TEST(BatchExporterTest, DefaultsComeFromTheSharedConstants) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporter exporter(sink);

    EXPECT_EQ(exporter.options().max_batch, tinyrpc::TRACE_BATCH_MAX_SPANS);
    EXPECT_EQ(exporter.options().max_queue, tinyrpc::TRACE_BATCH_QUEUE_MAX_SPANS);
    EXPECT_EQ(exporter.options().flush_interval_ms, tinyrpc::TRACE_BATCH_FLUSH_INTERVAL_MS);
}

// A zero batch size would leave the worker with nothing to hand the sink; it is clamped
// rather than turned into a hang.
TEST(BatchExporterTest, ClampsADegenerateBatchSize) {
    auto sink = std::make_shared<RecordingSink>();
    BatchExporterOptions options;
    options.max_batch = 0;
    options.max_queue = 0;
    options.flush_interval_ms = 5;
    BatchExporter exporter(sink, options);

    exporter.export_span(make_span(1));
    exporter.flush();

    EXPECT_EQ(exporter.options().max_batch, 1U);
    EXPECT_EQ(sink->span_count(), 1U);
}

}  // namespace
