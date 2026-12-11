#ifndef TINYRPC_TRACE_BATCH_EXPORTER_HPP
#define TINYRPC_TRACE_BATCH_EXPORTER_HPP

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/span.hpp"

namespace tinyrpc::trace {

// Composition knobs. Plain aggregate so a caller can name only what it cares about.
struct BatchExporterOptions {
    // Spans handed to the sink in one call. Reaching it flushes immediately, without
    // waiting out the interval.
    std::size_t max_batch = TRACE_BATCH_MAX_SPANS;
    // Spans held before new ones are dropped. The bound is the whole point: a collector
    // that stops reading must cost a counter, not the process.
    std::size_t max_queue = TRACE_BATCH_QUEUE_MAX_SPANS;
    // Longest a span waits in the queue. It bounds the age of a trace in an otherwise
    // idle process, where a batch would never fill.
    std::uint32_t flush_interval_ms = TRACE_BATCH_FLUSH_INTERVAL_MS;
};

// Decorator that moves the export off the caller's thread and into batches.
//
// export_span only appends to a bounded queue and returns, so a reactor thread pays a
// mutex and a push instead of a write. One background thread drains the queue and hands
// the sink up to max_batch records per call, which is what makes a sink with a fixed
// cost per delivery — an HTTP POST, an fsync — affordable: one call per batch instead of
// one per request. The thread is created at construction and joined after the queue is
// drained, so a destructed exporter has delivered everything it accepted.
//
// Nothing here can block a caller: when the queue is full the span is dropped and
// counted. Tracing is diagnostics, and losing samples is the correct trade against
// stalling the requests that produce them — the count is what tells an operator the
// collector is not keeping up. The alternative, blocking a reactor, turns a slow
// collector into a stalled server.
//
// The sink is held by shared_ptr rather than reference so the thread's use of it cannot
// outlive the caller's ownership by accident; the sink itself may block, which is the
// entire reason this class exists.
class BatchExporter final : public Exporter {
public:
    using Options = BatchExporterOptions;

    explicit BatchExporter(std::shared_ptr<Exporter> sink, Options options = {})
        : sink_(std::move(sink)), options_(options) {
        if (options_.max_batch == 0) {
            options_.max_batch = 1;
        }
        if (options_.max_queue < options_.max_batch) {
            options_.max_queue = options_.max_batch;
        }
        worker_ = std::thread([this] { run(); });
    }

    // Delivers whatever is still queued before returning, then stops the thread: a sink
    // that is destroyed while spans are in flight would lose them silently.
    ~BatchExporter() override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void export_span(const SpanRecord& span) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= options_.max_queue) {
            ++dropped_;
            return;
        }
        queue_.push_back(span);
        if (queue_.size() >= options_.max_batch) {
            wake_.notify_one();
        }
    }

    void export_batch(const std::vector<SpanRecord>& spans) override {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const SpanRecord& span : spans) {
            if (queue_.size() >= options_.max_queue) {
                ++dropped_;
                continue;
            }
            queue_.push_back(span);
        }
        if (queue_.size() >= options_.max_batch) {
            wake_.notify_one();
        }
    }

    // Returns once everything accepted so far has reached the sink, without waiting for
    // the destructor. For a shutdown path that wants the trace out before the process
    // exits, and for a test that would otherwise have to wait out the interval.
    void flush() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            flush_requested_ = true;
        }
        wake_.notify_all();
        std::unique_lock<std::mutex> lock(mutex_);
        drained_.wait(lock, [this] { return queue_.empty() && in_flight_ == 0; });
    }

    // Spans the sink has taken. Read under the lock so a caller polling it after flush()
    // sees the final value; the hot path never reads it.
    std::uint64_t exported_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return written_;
    }

    // Spans refused because the queue was full. A number that keeps growing is the signal
    // that the sink cannot keep up with the sample rate.
    std::uint64_t dropped_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    const Options& options() const noexcept { return options_; }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            if (queue_.empty()) {
                if (stopping_) {
                    return;
                }
                // A flush with nothing queued is already satisfied; clearing the request
                // here keeps the predicate from waking us straight back up.
                if (flush_requested_) {
                    flush_requested_ = false;
                    drained_.notify_all();
                }
                // Woken by a full batch, by flush(), or by the interval running out. The
                // predicate is what makes the wakeups spurious-safe.
                wake_.wait_for(lock, std::chrono::milliseconds(options_.flush_interval_ms), [this] {
                    return stopping_ || flush_requested_ || queue_.size() >= options_.max_batch;
                });
                continue;
            }

            const std::size_t take = std::min(options_.max_batch, queue_.size());
            std::vector<SpanRecord> batch;
            batch.reserve(take);
            for (std::size_t index = 0; index < take; ++index) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
            flush_requested_ = false;
            ++in_flight_;
            lock.unlock();

            // The sink's cost is paid here, on this thread, with no lock held: a slow
            // collector must not hold up the reactors enqueueing behind the mutex.
            sink_->export_batch(batch);

            lock.lock();
            --in_flight_;
            written_ += batch.size();
            drained_.notify_all();
        }
    }

    std::shared_ptr<Exporter> sink_;
    Options options_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable drained_;
    std::deque<SpanRecord> queue_;
    std::uint64_t written_ = 0;
    std::uint64_t dropped_ = 0;
    std::size_t in_flight_ = 0;
    bool stopping_ = false;
    bool flush_requested_ = false;
    std::thread worker_;
};

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_BATCH_EXPORTER_HPP
