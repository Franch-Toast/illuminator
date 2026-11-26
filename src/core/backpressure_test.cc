#include "src/core/backpressure.h"

#include <gtest/gtest.h>

namespace illuminator::core {

TEST(BackpressureTest, EntersAtHighWatermarkAndRecoversAtLowWatermark) {
  Backpressure pressure(BackpressureLimits{100, 1000, 2000});

  EXPECT_TRUE(pressure.TryAcquire(80, 800, 1600).ok());
  EXPECT_EQ(pressure.state(), BackpressureState::kPressured);
  EXPECT_EQ(pressure.backpressure_events(), 1u);

  pressure.Release(29, 299, 599);
  EXPECT_EQ(pressure.state(), BackpressureState::kPressured);
  pressure.Release(1, 1, 1);
  EXPECT_EQ(pressure.state(), BackpressureState::kNormal);

  EXPECT_FALSE(pressure.TryAcquire(101, 0, 0).ok());
  EXPECT_EQ(pressure.dropped(), 1u);
  EXPECT_EQ(pressure.backpressure_events(), 2u);
}

TEST(BackpressureTest, CapacityLimitsRejectWithoutChangingUsage) {
  Backpressure pressure(BackpressureLimits{10, 100, 200});
  ASSERT_TRUE(pressure.TryAcquire(5, 50, 100).ok());

  EXPECT_FALSE(pressure.TryAcquire(6, 1, 1).ok());
  EXPECT_EQ(pressure.records(), 5u);
  EXPECT_EQ(pressure.bytes(), 50u);
  EXPECT_EQ(pressure.global_bytes(), 100u);
}

}  // namespace illuminator::core
