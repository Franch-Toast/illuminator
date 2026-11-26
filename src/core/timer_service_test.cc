#include "src/core/timer_service.h"

#include <array>

#include <gtest/gtest.h>

#include "src/testkit/manual_clock.h"

namespace illuminator::core {

namespace {
class FakeTimerFd final : public TimerFd {
 public:
  int fd() const noexcept override { return 91; }
  Status ArmAt(uint64_t deadline_ns) noexcept override {
    armed_deadline = deadline_ns;
    return Status::Ok();
  }
  Status Consume() noexcept override {
    ++consume_count;
    return Status::Ok();
  }

  uint64_t armed_deadline = 0;
  uint32_t consume_count = 0;
};

struct FiredTimers {
  std::array<uint64_t, 8> scheduled{};
  std::array<uint64_t, 8> observed{};
  size_t count = 0;
};

void Record(void* context, uint64_t scheduled_ns, uint64_t now_ns) {
  auto* fired = static_cast<FiredTimers*>(context);
  fired->scheduled[fired->count] = scheduled_ns;
  fired->observed[fired->count] = now_ns;
  ++fired->count;
}
}  // namespace

TEST(TimerServiceTest, FiresAtBoundaryAndMergesSameTickTimers) {
  illuminator::testkit::ManualClock clock(100);
  FakeTimerFd timer_fd;
  TimerService timers(clock, timer_fd, 4);
  FiredTimers fired;
  TimerId first = 0;
  TimerId second = 0;
  ASSERT_TRUE(timers.ScheduleAt(110, 0, &Record, &fired, &first).ok());
  ASSERT_TRUE(timers.ScheduleAt(110, 0, &Record, &fired, &second).ok());

  timers.DispatchDue(109);
  EXPECT_EQ(fired.count, 0u);
  timers.DispatchDue(110);

  EXPECT_EQ(fired.count, 2u);
  EXPECT_EQ(fired.scheduled[0], 110u);
  EXPECT_EQ(fired.observed[0], 110u);
  EXPECT_EQ(timers.size(), 0u);
}

TEST(TimerServiceTest, FireOnceSkipsMissedPeriodsAndUsesNowPlusPeriod) {
  illuminator::testkit::ManualClock clock(10);
  FakeTimerFd timer_fd;
  TimerService timers(clock, timer_fd, 4);
  FiredTimers fired;
  TimerId repeating = 0;
  ASSERT_TRUE(timers.ScheduleAt(10, 10, &Record, &fired, &repeating).ok());

  timers.DispatchDue(55);
  EXPECT_EQ(fired.count, 1u);
  EXPECT_EQ(fired.scheduled[0], 10u);
  EXPECT_EQ(fired.observed[0], 55u);
  EXPECT_EQ(timer_fd.armed_deadline, 65u);

  timers.DispatchDue(64);
  EXPECT_EQ(fired.count, 1u);
  timers.DispatchDue(65);
  EXPECT_EQ(fired.count, 2u);
  EXPECT_EQ(fired.scheduled[1], 65u);
}

TEST(TimerServiceTest, CancelAndCapacityBoundariesAreChecked) {
  illuminator::testkit::ManualClock clock(1);
  FakeTimerFd timer_fd;
  TimerService timers(clock, timer_fd, 1);
  FiredTimers fired;
  TimerId first = 0;
  TimerId second = 0;
  ASSERT_TRUE(timers.ScheduleAt(10, 0, &Record, &fired, &first).ok());
  EXPECT_EQ(timers.ScheduleAt(20, 0, &Record, &fired, &second).code(), StatusCode::kQuota);
  ASSERT_TRUE(timers.Cancel(first).ok());
  EXPECT_EQ(timers.size(), 0u);
  EXPECT_FALSE(timers.Cancel(first).ok());
}

}  // namespace illuminator::core
