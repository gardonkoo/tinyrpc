#include "tinyrpc/timer/timer_wheel.hpp"

#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

namespace {

using tinyrpc::TimerWheel;

TEST(TimerWheelTest, FiresAfterDelay) {
    TimerWheel wheel(64, 10);
    wheel.advance(1000);

    int fired = 0;
    const std::uint64_t id = wheel.schedule(50, [&fired] { ++fired; });
    EXPECT_NE(id, 0U);
    EXPECT_EQ(wheel.size(), 1U);

    EXPECT_EQ(wheel.advance(1049), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.advance(1050), 1U);
    EXPECT_EQ(fired, 1);
    EXPECT_EQ(wheel.size(), 0U);
}

TEST(TimerWheelTest, CancelPreventsFiring) {
    TimerWheel wheel(64, 10);
    wheel.start(1000);
    int fired = 0;
    const std::uint64_t id = wheel.schedule(30, [&fired] { ++fired; });

    EXPECT_TRUE(wheel.cancel(id));
    EXPECT_FALSE(wheel.cancel(id));
    EXPECT_EQ(wheel.advance(1030), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.cancelled_count(), 1U);
    EXPECT_EQ(wheel.size(), 0U);
}

TEST(TimerWheelTest, FiresInDeadlineOrder) {
    // A synthetic timeline: the origin is the caller's to pick, and zero is a choice here
    // rather than the assumption the wheel used to make on its own.
    TimerWheel wheel(64, 10);
    wheel.start(0);
    std::vector<int> order;
    wheel.schedule(30, [&order] { order.push_back(30); });
    wheel.schedule(10, [&order] { order.push_back(10); });
    wheel.schedule(20, [&order] { order.push_back(20); });

    EXPECT_EQ(wheel.advance(10), 1U);
    EXPECT_EQ(wheel.advance(20), 1U);
    EXPECT_EQ(wheel.advance(30), 1U);
    ASSERT_EQ(order.size(), 3U);
    EXPECT_EQ(order[0], 10);
    EXPECT_EQ(order[1], 20);
    EXPECT_EQ(order[2], 30);
}

TEST(TimerWheelTest, HandlesDelaysBeyondOneRound) {
    // Eight slots of ten milliseconds: one round spans 80 ms.
    TimerWheel wheel(8, 10);
    wheel.start(0);
    int fired = 0;
    wheel.schedule(85, [&fired] { ++fired; });
    wheel.schedule(200, [&fired] { ++fired; });

    EXPECT_EQ(wheel.advance(84), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.advance(85), 1U);
    EXPECT_EQ(fired, 1);
    EXPECT_EQ(wheel.advance(199), 0U);
    EXPECT_EQ(wheel.advance(200), 1U);
    EXPECT_EQ(fired, 2);
}

TEST(TimerWheelTest, LargeJumpFiresEveryExpiredTimer) {
    TimerWheel wheel(8, 10);
    wheel.start(0);
    int fired = 0;
    wheel.schedule(900, [&fired] { ++fired; });
    wheel.schedule(1500, [&fired] { ++fired; });

    EXPECT_EQ(wheel.advance(1000), 1U);
    EXPECT_EQ(fired, 1);
    EXPECT_EQ(wheel.advance(1500), 1U);
    EXPECT_EQ(fired, 2);
}

TEST(TimerWheelTest, CallbackMayScheduleAnotherTimer) {
    TimerWheel wheel(64, 10);
    wheel.start(0);
    int first = 0;
    int second = 0;
    wheel.schedule(10, [&wheel, &first, &second] {
        ++first;
        wheel.schedule(20, [&second] { ++second; });
    });

    EXPECT_EQ(wheel.advance(10), 1U);
    EXPECT_EQ(first, 1);
    EXPECT_EQ(second, 0);
    EXPECT_EQ(wheel.advance(30), 1U);
    EXPECT_EQ(second, 1);
}

TEST(TimerWheelTest, IgnoresBackwardsTimeAndTracksMetrics) {
    TimerWheel wheel(64, 10);
    wheel.start(0);
    wheel.schedule(10, [] {});
    const std::uint64_t cancelled_id = wheel.schedule(20, [] {});
    EXPECT_TRUE(wheel.cancel(cancelled_id));

    EXPECT_EQ(wheel.advance(5), 0U);
    EXPECT_EQ(wheel.advance(4), 0U);
    EXPECT_EQ(wheel.advance(40), 1U);
    EXPECT_EQ(wheel.advance(60), 0U);
    EXPECT_EQ(wheel.scheduled_count(), 2U);
    EXPECT_EQ(wheel.fired_count(), 1U);
    EXPECT_EQ(wheel.cancelled_count(), 1U);
    EXPECT_EQ(wheel.now_ms(), 60U);
}

TEST(TimerWheelTest, FiresDeadlineInsideElapsedTick) {
    TimerWheel wheel(64, 100);
    wheel.start(0);
    int fired = 0;
    wheel.schedule(80, [&fired] { ++fired; });

    EXPECT_EQ(wheel.advance(100), 1U);
    EXPECT_EQ(fired, 1);
    EXPECT_EQ(wheel.size(), 0U);
}

TEST(TimerWheelTest, ClearsPendingTimersWithoutFiring) {
    TimerWheel wheel(64, 10);
    int fired = 0;
    wheel.schedule(10, [&fired] { ++fired; });
    wheel.schedule(30, [&fired] { ++fired; });

    wheel.clear();
    EXPECT_EQ(wheel.size(), 0U);
    EXPECT_EQ(wheel.advance(50), 0U);
    EXPECT_EQ(fired, 0);
}

// The wheel does not own a clock, so a delay means nothing until the caller says where its timeline
// starts. Zero was the origin it used to assume, and a caller whose timestamps came from a real
// monotonic clock had everything it armed fire on the first tick.
TEST(TimerWheelTest, RefusesToArmBeforeItHasAnOrigin) {
    TimerWheel wheel(64, 10);
    int fired = 0;

    EXPECT_EQ(wheel.schedule(50, [&fired] { ++fired; }), 0U);
    EXPECT_EQ(wheel.size(), 0U);
    EXPECT_EQ(wheel.scheduled_count(), 0U);
    EXPECT_EQ(wheel.advance(1'700'000'000'000), 0U);
    EXPECT_EQ(fired, 0);
}

// The case the audit named: armed after the origin and before the first advance, it still fires at
// its delay instead of on the first sweep.
TEST(TimerWheelTest, ArmsBeforeTheFirstAdvanceAndFiresAtItsDelay) {
    TimerWheel wheel(64, 10);
    wheel.start(1000);
    int fired = 0;
    ASSERT_NE(wheel.schedule(50, [&fired] { ++fired; }), 0U);

    EXPECT_EQ(wheel.advance(1010), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.advance(1049), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.advance(1050), 1U);
    EXPECT_EQ(fired, 1);
}

// A monotonic millisecond clock does not start at zero, and where it starts no longer matters: only
// the distance between the origin and the deadline does.
TEST(TimerWheelTest, TheOriginDoesNotHaveToBeZero) {
    static constexpr std::uint64_t ORIGIN = 1'700'000'000'000;
    TimerWheel wheel(64, 10);
    wheel.start(ORIGIN);
    int fired = 0;
    ASSERT_NE(wheel.schedule(20, [&fired] { ++fired; }), 0U);

    EXPECT_EQ(wheel.advance(ORIGIN + 10), 0U);
    EXPECT_EQ(fired, 0);
    EXPECT_EQ(wheel.advance(ORIGIN + 20), 1U);
    EXPECT_EQ(fired, 1);
}

// A caller that never calls start() is not left without an origin: the first advance is one.
TEST(TimerWheelTest, TheFirstAdvanceCanBeTheOrigin) {
    TimerWheel wheel(64, 10);
    int fired = 0;
    EXPECT_EQ(wheel.advance(5000), 0U);

    ASSERT_NE(wheel.schedule(30, [&fired] { ++fired; }), 0U);
    EXPECT_EQ(wheel.advance(5029), 0U);
    EXPECT_EQ(wheel.advance(5030), 1U);
    EXPECT_EQ(fired, 1);
}

// Starting again is what a restarted owner does, and it must not move the origin: the deadlines
// already on the wheel were measured from the first one, and a wheel that re-anchored would leave
// them permanently in the past -- which is how a restarted server stops firing any timer at all.
TEST(TimerWheelTest, ASecondStartLeavesTheOriginAlone) {
    TimerWheel wheel(64, 10);
    wheel.start(1000);
    int fired = 0;
    ASSERT_NE(wheel.schedule(50, [&fired] { ++fired; }), 0U);

    wheel.start(9000);
    EXPECT_EQ(wheel.advance(1050), 1U);
    EXPECT_EQ(fired, 1);
}

}  // namespace
