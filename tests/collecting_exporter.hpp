#ifndef TINYRPC_TESTS_COLLECTING_EXPORTER_HPP
#define TINYRPC_TESTS_COLLECTING_EXPORTER_HPP

#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>
#include <vector>

#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/span.hpp"

namespace tinyrpc::testing {

// Exporter that keeps what it was handed, so a test can assert on the records instead
// of on a stream of text. Shared by the tests that attach a pipeline to a server, a
// channel or the client facade; a header rather than a copy per file because the wait
// below is subtle enough that three variants of it would drift.
class CollectingExporter final : public tinyrpc::trace::Exporter {
public:
    void export_span(const tinyrpc::trace::SpanRecord& span) override {
        std::lock_guard<std::mutex> lock(mutex_);
        spans_.push_back(span);
    }

    std::vector<tinyrpc::trace::SpanRecord> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return spans_;
    }

    std::size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return spans_.size();
    }

    // A server exports after the answer is queued, so a caller that already has the
    // response can still be ahead of the exporter. A client exports before it returns,
    // for which this simply succeeds on the first look.
    bool wait_for_count(std::size_t expected) const {
        for (int spin = 0; spin < 2000; ++spin) {
            if (count() == expected) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return count() == expected;
    }

private:
    mutable std::mutex mutex_;
    std::vector<tinyrpc::trace::SpanRecord> spans_;
};

}  // namespace tinyrpc::testing

#endif  // TINYRPC_TESTS_COLLECTING_EXPORTER_HPP
