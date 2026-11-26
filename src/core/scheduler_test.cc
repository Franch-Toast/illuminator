#include "src/core/scheduler.h"

#include <array>

#include <gtest/gtest.h>

namespace illuminator::core {

namespace {
void Noop(void* context, const Budget& budget) {
  (void)context;
  (void)budget;
}
}  // namespace

TEST(SchedulerTest, RotatesInstancesAndEnforcesOneInflightTask) {
  Scheduler scheduler(8);
  std::array<InstanceHandle, 3> instances{};
  for (size_t index = 0; index < instances.size(); ++index) {
    ASSERT_TRUE(scheduler.Register(static_cast<uint32_t>(index + 1), Band::kNormal, Budget{},
                                   &instances[index]).ok());
    ASSERT_TRUE(scheduler.Enqueue(instances[index], ScheduledTask{&Noop, nullptr}).ok());
    ASSERT_TRUE(scheduler.Enqueue(instances[index], ScheduledTask{&Noop, nullptr}).ok());
  }

  const std::array<uint32_t, 6> expected_ids{1, 2, 3, 1, 2, 3};
  for (uint32_t expected_id : expected_ids) {
    ScheduledWork work;
    ASSERT_TRUE(scheduler.TryTake(&work));
    EXPECT_EQ(work.instance_id, expected_id);
    EXPECT_EQ(work.budget.max_step_us, 300u);
    EXPECT_EQ(work.budget.max_bytes, 64u * 1024u);
    EXPECT_TRUE(scheduler.IsInFlight(work.instance));
    EXPECT_TRUE(scheduler.Complete(work.instance, 301, 64 * 1024).ok());
  }
  EXPECT_EQ(scheduler.over_budget_steps(instances[0]), 2u);
  EXPECT_EQ(scheduler.budget_exhausted_steps(instances[0]), 2u);
}

TEST(SchedulerTest, QueuedWorkForRunningInstanceWaitsForCompletion) {
  Scheduler scheduler(1);
  InstanceHandle instance;
  ASSERT_TRUE(scheduler.Register(10, Band::kRealtime, Budget{}, &instance).ok());
  ASSERT_TRUE(scheduler.Enqueue(instance, ScheduledTask{&Noop, nullptr}).ok());
  ASSERT_TRUE(scheduler.Enqueue(instance, ScheduledTask{&Noop, nullptr}).ok());

  ScheduledWork first;
  ASSERT_TRUE(scheduler.TryTake(&first));
  ScheduledWork second;
  EXPECT_FALSE(scheduler.TryTake(&second));
  ASSERT_TRUE(scheduler.Complete(instance, 100, 10).ok());
  ASSERT_TRUE(scheduler.TryTake(&second));
  EXPECT_EQ(second.instance_id, 10u);
  EXPECT_TRUE(scheduler.Complete(instance, 100, 10).ok());
}

}  // namespace illuminator::core
