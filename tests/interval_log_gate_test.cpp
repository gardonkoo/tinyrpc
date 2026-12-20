#include "tinyrpc/log/interval_log_gate.hpp"

#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "test_log_capture.hpp"

namespace {

using tinyrpc::log::IntervalLogGate;
using tinyrpc::test::LogSinkGuard;

// The clock every gate in this file reads, so a window can be closed without sleeping.
std::uint64_t window_ms = 0;

std::uint64_t fake_clock() noexcept {
    return window_ms;
}

TEST(IntervalLogGateTest, AdmitsTheFirstEventAndNothingElseInTheSameWindow) {
    LogSinkGuard capture("gate-window");
    ASSERT_TRUE(capture.ok());
    window_ms = 1000;
    IntervalLogGate gate("subject for the window test", 1000, &fake_clock);

    EXPECT_TRUE(gate.admit());
    EXPECT_FALSE(gate.admit());
    EXPECT_FALSE(gate.admit());
    EXPECT_EQ(gate.held_back(), 2U);

    window_ms += 999;
    EXPECT_FALSE(gate.admit()) << "one millisecond short of the window is still inside it";

    window_ms += 1;
    EXPECT_TRUE(gate.admit()) << "the window that started at 1000 ends at 2000";
    EXPECT_EQ(gate.held_back(), 0U) << "opening a window reports and clears the count";
}

TEST(IntervalLogGateTest, ReportsWhatItHeldBackWhenTheNextWindowOpens) {
    LogSinkGuard capture("gate-rollup");
    ASSERT_TRUE(capture.ok());
    window_ms = 10'000;
    IntervalLogGate gate("shed for the roll-up test", 1000, &fake_clock);

    EXPECT_TRUE(gate.admit());
    for (int attempt = 0; attempt < 5; ++attempt) {
        EXPECT_FALSE(gate.admit());
    }
    window_ms += 1000;
    EXPECT_TRUE(gate.admit());

    const std::string text = capture.text();
    EXPECT_NE(text.find("shed for the roll-up test: 5 more in the last 1000 ms"), std::string::npos)
        << text;
}

TEST(IntervalLogGateTest, ReportsTheTailWhenItDies) {
    LogSinkGuard capture("gate-tail");
    ASSERT_TRUE(capture.ok());
    window_ms = 5000;
    {
        IntervalLogGate gate("stream drop for the tail test", 250, &fake_clock);
        EXPECT_TRUE(gate.admit());
        for (int attempt = 0; attempt < 3; ++attempt) {
            EXPECT_FALSE(gate.admit());
        }
    }

    const std::string text = capture.text();
    EXPECT_NE(text.find("stream drop for the tail test: 3 more in the last 250 ms"),
              std::string::npos)
        << text;
}

TEST(IntervalLogGateTest, EveryGateOwnsItsOwnWindow) {
    LogSinkGuard capture("gate-independent");
    ASSERT_TRUE(capture.ok());
    window_ms = 0;
    IntervalLogGate first("first subject", 1000, &fake_clock);
    IntervalLogGate second("second subject", 1000, &fake_clock);

    EXPECT_TRUE(first.admit());
    EXPECT_TRUE(second.admit()) << "a second gate opening is not the first gate's window";
    EXPECT_FALSE(first.admit());
    EXPECT_FALSE(second.admit());
    EXPECT_EQ(first.held_back(), 1U);
    EXPECT_EQ(second.held_back(), 1U);
}

TEST(IntervalLogGateTest, AZeroIntervalFallsBackToTheDefaultWindow) {
    LogSinkGuard capture("gate-zero");
    ASSERT_TRUE(capture.ok());
    window_ms = 0;
    IntervalLogGate gate("subject with no interval", 0, &fake_clock);

    EXPECT_TRUE(gate.admit());
    EXPECT_FALSE(gate.admit());
    window_ms += tinyrpc::DIAGNOSTIC_LOG_INTERVAL_MS - 1;
    EXPECT_FALSE(gate.admit());
    window_ms += 1;
    EXPECT_TRUE(gate.admit());
}

}  // namespace
