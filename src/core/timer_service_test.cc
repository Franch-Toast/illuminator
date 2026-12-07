#include "src/core/timer_service.h"

#include <array>
#include <vector>

#include <gtest/gtest.h>

#include "src/testkit/manual_clock.h"
#include "src/testkit/scripted_reactor.h"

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

TEST(TimerServiceTest, FiresCallbackTimersAtBoundary) {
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

TEST(TimerServiceTest, FireOnceSkipsMissedPeriodsAndPreservesAbsolutePhase) {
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
    EXPECT_EQ(timer_fd.armed_deadline, 60u);

    timers.DispatchDue(59);
    EXPECT_EQ(fired.count, 1u);
    timers.DispatchDue(60);
    EXPECT_EQ(fired.count, 2u);
    EXPECT_EQ(fired.scheduled[1], 60u);
}

TEST(TimerServiceTest, CancelAndCapacityBoundariesAreChecked) {
    illuminator::testkit::ManualClock clock(1);
    FakeTimerFd timer_fd;
    TimerService timers(clock, timer_fd, 1);
    FiredTimers fired;
    TimerId first = 0;
    TimerId second = 0;
    ASSERT_TRUE(timers.ScheduleAt(10, 0, &Record, &fired, &first).ok());
    EXPECT_EQ(timers.ScheduleAt(20, 0, &Record, &fired, &second).code(),
              StatusCode::kQuota);
    ASSERT_TRUE(timers.Cancel(first).ok());
    EXPECT_EQ(timers.size(), 0u);
    EXPECT_FALSE(timers.Cancel(first).ok());
}

TEST(TimerServiceTest, SkipDropsLateTickAndFiresAtNextAbsoluteDeadline) {
    testkit::ManualClock clock(1);
    FakeTimerFd fd;
    TimerService timers(clock, fd, 1);
    FiredTimers fired;
    TimerId id;
    ASSERT_TRUE(
        timers.ScheduleAt(10, 10, &Record, &fired, &id, MisfirePolicy::kSkip)
            .ok());
    timers.DispatchDue(55);
    EXPECT_EQ(fired.count, 0u);
    EXPECT_EQ(fd.armed_deadline, 60u);
    timers.DispatchDue(60);
    ASSERT_EQ(fired.count, 1u);
    EXPECT_EQ(fired.scheduled[0], 60u);
    EXPECT_EQ(fired.observed[0], 60u);
}

TEST(TimerServiceTest, BackfillReplaysScheduledTimesWithBoundedCatchup) {
    testkit::ManualClock clock(1);
    FakeTimerFd fd;
    TimerService timers(clock, fd, 1);
    FiredTimers fired;
    TimerId id;
    ASSERT_TRUE(
        timers
            .ScheduleAt(10, 10, &Record, &fired, &id, MisfirePolicy::kBackfill)
            .ok());
    timers.DispatchDue(55);
    ASSERT_EQ(fired.count, 5u);
    for (size_t i = 0; i < fired.count; ++i) {
        EXPECT_EQ(fired.scheduled[i], 10 * (i + 1));
        EXPECT_EQ(fired.observed[i], 55u);
    }
    EXPECT_EQ(fd.armed_deadline, 60u);
    fired.count = 0;
    timers.DispatchDue(1000);
    ASSERT_EQ(fired.count, TimerService::kMaxBackfill);
    EXPECT_EQ(fired.scheduled[0], 60u);
    EXPECT_EQ(fired.scheduled[7], 130u);
    EXPECT_EQ(fd.armed_deadline, 1010u);
}

TEST(TimerServiceTest, OneReadableWakeupEnqueuesOneBatchAndOneStepPerInstance) {
    testkit::ManualClock clock(10);
    testkit::ScriptedReactor reactor(clock);
    FakeTimerFd fd;
    Scheduler scheduler(2);
    TimerService timers(clock, fd, scheduler, 3);
    ASSERT_TRUE(timers.Attach(reactor).ok());
    InstanceHandle a, b;
    ASSERT_TRUE(scheduler.Register(1, Band::kNormal, {}, &a).ok());
    ASSERT_TRUE(scheduler.Register(2, Band::kNormal, {}, &b).ok());
    size_t steps = 0;
    const ScheduledTask task{
        [](void* p, const Budget&) { ++*static_cast<size_t*>(p); }, &steps};
    TimerId id;
    ASSERT_TRUE(timers.ScheduleTaskAt(10, 0, a, task, &id).ok());
    ASSERT_TRUE(timers.ScheduleTaskAt(10, 0, a, task, &id).ok());
    ASSERT_TRUE(timers.ScheduleTaskAt(10, 0, b, task, &id).ok());
    ASSERT_TRUE(reactor.Fire(fd.fd(), kReadable).ok());
    EXPECT_EQ(fd.consume_count, 1u);
    EXPECT_EQ(timers.readable_wakeups(), 1u);
    EXPECT_EQ(timers.batch_dispatches(), 1u);
    ScheduledWork work;
    std::array<size_t, 2> per_instance{};
    while (scheduler.TryTake(&work)) {
        ++per_instance[work.instance_id - 1];
        work.task.callback(work.task.context, work.budget);
        ASSERT_TRUE(scheduler.Complete(work.instance, 1, 1).ok());
    }
    EXPECT_EQ(steps, 2u);
    EXPECT_EQ(per_instance[0], 1u);
    EXPECT_EQ(per_instance[1], 1u);
}

TEST(TimerServiceTest, HundredOneMillisecondTicksDoNotAccumulateLateness) {
    testkit::ManualClock clock(1);
    FakeTimerFd fd;
    TimerService timers(clock, fd, 1);
    std::vector<uint64_t> scheduled;
    TimerId id;
    ASSERT_TRUE(timers
                    .ScheduleAt(
                        1000000, 1000000,
                        [](void* p, uint64_t deadline, uint64_t) {
                            static_cast<std::vector<uint64_t>*>(p)->push_back(
                                deadline);
                        },
                        &scheduled, &id)
                    .ok());
    for (uint64_t i = 1; i <= 100; ++i)
        timers.DispatchDue(i * 1000000 + 300000);
    ASSERT_EQ(scheduled.size(), 100u);
    for (size_t i = 0; i < scheduled.size(); ++i)
        EXPECT_EQ(scheduled[i], (i + 1) * 1000000);
    EXPECT_EQ(fd.armed_deadline, 101000000u);
}

TEST(TimerServiceTest, CallbackCanCancelCollectedPeerAndItsOwnRecurrence) {
    testkit::ManualClock clock(1);
    FakeTimerFd fd;
    TimerService timers(clock, fd, 2);
    struct Context {
        TimerService* timers;
        TimerId self = 0, peer = 0;
        size_t calls = 0;
    } context{&timers};
    FiredTimers peer;
    ASSERT_TRUE(timers
                    .ScheduleAt(
                        10, 10,
                        [](void* p, uint64_t, uint64_t) {
                            auto& c = *static_cast<Context*>(p);
                            ++c.calls;
                            EXPECT_TRUE(c.timers->Cancel(c.self).ok());
                            EXPECT_TRUE(c.timers->Cancel(c.peer).ok());
                        },
                        &context, &context.self, MisfirePolicy::kBackfill)
                    .ok());
    ASSERT_TRUE(timers.ScheduleAt(20, 0, &Record, &peer, &context.peer).ok());
    timers.DispatchDue(35);
    EXPECT_EQ(context.calls, 1u);
    EXPECT_EQ(peer.count, 0u);
    EXPECT_EQ(timers.size(), 0u);
}

}  // namespace illuminator::core
