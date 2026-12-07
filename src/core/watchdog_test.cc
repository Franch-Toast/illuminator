#include "src/core/watchdog.h"

#include <array>
#include <vector>

#include <gtest/gtest.h>

#include "src/testkit/manual_clock.h"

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

TEST(WatchdogTest, PeriodicPollRequestsStopThenQuarantineAndResetsOnRecovery) {
    testkit::ManualClock clock(1);
    class Timer final : public TimerFd {
       public:
        int fd() const noexcept override { return 77; }
        Status ArmAt(uint64_t deadline) noexcept override {
            next = deadline;
            return Status::Ok();
        }
        Status Consume() noexcept override { return Status::Ok(); }
        uint64_t next = 0;
    } fd;
    TimerService timers(clock, fd);
    Watchdog watchdog;
    struct Results {
        std::vector<StallEvent> events;
        std::vector<uint32_t> stop, quarantine;
    } results;
    Watchdog::Hooks hooks;
    hooks.context = &results;
    hooks.event = [](void* p, const StallEvent& event) {
        static_cast<Results*>(p)->events.push_back(event);
    };
    hooks.request_stop = [](void* p, uint32_t id) {
        static_cast<Results*>(p)->stop.push_back(id);
    };
    hooks.request_quarantine = [](void* p, uint32_t id) {
        static_cast<Results*>(p)->quarantine.push_back(id);
    };
    ASSERT_TRUE(watchdog.Register(7).ok());
    ASSERT_TRUE(watchdog.Start(timers, {1000000000, 2, 4}, hooks).ok());
    ASSERT_TRUE(watchdog.StepStarted(7, 1).ok());
    EXPECT_EQ(fd.next, 1000000001u);
    for (uint64_t tick = 1; tick <= 5; ++tick)
        timers.DispatchDue(tick * 1000000000 + 1);
    ASSERT_EQ(results.events.size(), 5u);
    EXPECT_EQ(results.stop, std::vector<uint32_t>({7}));
    EXPECT_EQ(results.quarantine, std::vector<uint32_t>({7}));
    EXPECT_EQ(results.events[1].action, StallAction::kStop);
    EXPECT_EQ(results.events[3].action, StallAction::kQuarantine);
    EXPECT_EQ(watchdog.stalled_count(), 5u);
    EXPECT_EQ(watchdog.stop_requests(), 1u);
    EXPECT_EQ(watchdog.quarantine_requests(), 1u);
    ASSERT_TRUE(watchdog.StepFinished(7).ok());
    EXPECT_EQ(watchdog.consecutive_stalls(7), 0u);
    ASSERT_TRUE(watchdog.StepStarted(7, 5000000001).ok());
    timers.DispatchDue(6000000001);
    EXPECT_EQ(watchdog.consecutive_stalls(7), 1u);
    EXPECT_EQ(watchdog.stop_requests(), 1u);
    ASSERT_TRUE(watchdog.StepFinished(7).ok());
    watchdog.Stop();
    EXPECT_EQ(timers.size(), 0u);
    timers.DispatchDue(9000000001);
    EXPECT_EQ(results.events.size(), 6u);
}

}  // namespace illuminator::core
