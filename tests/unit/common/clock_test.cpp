#include "minidb/common/clock.h"

#include <cstdint>

#include <gtest/gtest.h>

namespace minidb::common {
namespace {

TEST(FakeClockTest, StartsAtZero) {
    FakeClock clock;
    EXPECT_EQ(clock.NowMicros(), 0u);
    EXPECT_EQ(clock.SteadyMicros(), 0);
}

TEST(FakeClockTest, SetAndAdvanceBothClocks) {
    FakeClock clock;
    clock.SetNowMicros(1'000);
    clock.SetSteadyMicros(-500);
    EXPECT_EQ(clock.NowMicros(), 1'000u);
    EXPECT_EQ(clock.SteadyMicros(), -500);

    clock.AdvanceMicros(250);
    EXPECT_EQ(clock.NowMicros(), 1'250u);
    EXPECT_EQ(clock.SteadyMicros(), -250);

    clock.AdvanceMicros(-100);
    EXPECT_EQ(clock.NowMicros(), 1'150u);
    EXPECT_EQ(clock.SteadyMicros(), -350);
}

TEST(FakeClockTest, AdvancingBackwardsSaturatesWallClockAtZero) {
    FakeClock clock;
    clock.SetNowMicros(10);
    clock.AdvanceMicros(-100);
    EXPECT_EQ(clock.NowMicros(), 0u);
}

TEST(SystemClockTest, SteadyClockIsMonotonic) {
    SystemClock clock;
    const auto first = clock.SteadyMicros();
    const auto second = clock.SteadyMicros();
    EXPECT_GE(second, first);
    EXPECT_GT(clock.NowMicros(), 0u);
}

} // namespace
} // namespace minidb::common
