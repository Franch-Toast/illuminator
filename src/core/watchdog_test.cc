#include "src/core/watchdog.h"

#include <array>

#include <gtest/gtest.h>

namespace illuminator::core {

namespace {
struct CollectedEvents {
  std::array<StallEvent, 4> events{};
  size_t count = 0;
};

void Collect(void* context, const StallEvent& event) {
  auto* collected = static_cast<CollectedEvents*>(context);
  collected->events[collected->count++] = event;
}
}  // namespace

TEST(WatchdogTest, ReportsStallsAndEscalatesAfterLimit) {
  Watchdog watchdog(2);
  ASSERT_TRUE(watchdog.Register(7).ok());
  ASSERT_TRUE(watchdog.StepStarted(7, 100).ok());
  CollectedEvents collected;

  watchdog.Poll(3100, 3000, 3, StallAction::kStop, &Collect, &collected);
  watchdog.Poll(4100, 3000, 3, StallAction::kStop, &Collect, &collected);
  watchdog.Poll(5100, 3000, 3, StallAction::kStop, &Collect, &collected);

  ASSERT_EQ(collected.count, 3u);
  EXPECT_EQ(collected.events[0].action, StallAction::kObserve);
  EXPECT_EQ(collected.events[2].action, StallAction::kStop);
  EXPECT_EQ(collected.events[2].consecutive_stalls, 3u);
}

}  // namespace illuminator::core
