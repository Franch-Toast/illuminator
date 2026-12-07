#include "src/core/scheduler.h"

#include <array>
#include <atomic>
#include <thread>
#include <vector>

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
        ASSERT_TRUE(scheduler
                        .Register(static_cast<uint32_t>(index + 1),
                                  Band::kNormal, Budget{}, &instances[index])
                        .ok());
        ASSERT_TRUE(
            scheduler.Enqueue(instances[index], ScheduledTask{&Noop, nullptr})
                .ok());
        ASSERT_TRUE(
            scheduler.Enqueue(instances[index], ScheduledTask{&Noop, nullptr})
                .ok());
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
    ASSERT_TRUE(
        scheduler.Register(10, Band::kRealtime, Budget{}, &instance).ok());
    ASSERT_TRUE(
        scheduler.Enqueue(instance, ScheduledTask{&Noop, nullptr}).ok());
    ASSERT_TRUE(
        scheduler.Enqueue(instance, ScheduledTask{&Noop, nullptr}).ok());

    ScheduledWork first;
    ASSERT_TRUE(scheduler.TryTake(&first));
    ScheduledWork second;
    EXPECT_FALSE(scheduler.TryTake(&second));
    ASSERT_TRUE(scheduler.Complete(instance, 100, 10).ok());
    ASSERT_TRUE(scheduler.TryTake(&second));
    EXPECT_EQ(second.instance_id, 10u);
    EXPECT_TRUE(scheduler.Complete(instance, 100, 10).ok());
}

TEST(SchedulerTest,
     ConcurrentProducersAndWorkersPreserveEveryTaskAndSingleInflight) {
    constexpr size_t instances = 8, per_instance = 500;
    Scheduler scheduler(instances);
    std::array<InstanceHandle, instances> handles{};
    std::array<std::atomic<int>, instances> active{};
    std::array<size_t, instances>
        completions{};  // Deliberately non-atomic: TSan checks serialization.
    std::atomic<size_t> completed{0};
    for (size_t i = 0; i < instances; ++i) {
        active[i].store(0);
        ASSERT_TRUE(
            scheduler.Register(i + 1, static_cast<Band>(i % 4), {}, &handles[i])
                .ok());
    }
    std::vector<std::thread> workers;
    for (size_t i = 0; i < 8; ++i)
        workers.emplace_back([&] {
            while (completed.load() < instances * per_instance) {
                ScheduledWork work;
                if (!scheduler.TryTake(&work)) {
                    std::this_thread::yield();
                    continue;
                }
                const size_t id = work.instance_id - 1;
                EXPECT_EQ(active[id].fetch_add(1), 0);
                std::this_thread::yield();
                ++completions[id];
                EXPECT_EQ(active[id].fetch_sub(1), 1);
                EXPECT_TRUE(scheduler.Complete(work.instance, 1, 1).ok());
                ++completed;
            }
        });
    std::vector<std::thread> producers;
    for (size_t id = 0; id < instances; ++id)
        producers.emplace_back([&, id] {
            for (size_t i = 0; i < per_instance; ++i) {
                while (!scheduler.Enqueue(handles[id], {&Noop, nullptr}).ok())
                    std::this_thread::yield();
            }
        });
    for (auto& producer : producers)
        producer.join();
    for (auto& worker : workers)
        worker.join();
    for (size_t id = 0; id < instances; ++id) {
        EXPECT_EQ(completions[id], per_instance);
        EXPECT_TRUE(scheduler.Unregister(handles[id]).ok());
    }
}

TEST(SchedulerTest, TimerTickCoalescesEvenAfterCompletionAndWhilePending) {
    Scheduler scheduler(1);
    InstanceHandle instance;
    ASSERT_TRUE(scheduler.Register(1, Band::kNormal, {}, &instance).ok());
    const ScheduledRequest request{instance, {&Noop, nullptr}, 10};
    ASSERT_TRUE(scheduler.EnqueueBatch(&request, 1, 1).ok());
    ASSERT_TRUE(scheduler.EnqueueBatch(&request, 1, 2).ok());
    ScheduledWork work;
    ASSERT_TRUE(scheduler.TryTake(&work));
    ASSERT_TRUE(scheduler.Complete(instance, 1, 1).ok());
    ASSERT_TRUE(scheduler.EnqueueBatch(&request, 1, 1).ok());
    EXPECT_FALSE(scheduler.TryTake(&work));
    ASSERT_TRUE(scheduler.EnqueueBatch(&request, 1, 3).ok());
    ASSERT_TRUE(scheduler.TryTake(&work));
    EXPECT_TRUE(scheduler.Complete(instance, 1, 1).ok());
}

TEST(SchedulerTest, BandReserveBoundsBackgroundWaitUnderControlFlood) {
    for (size_t reserve : {1u, 3u}) {
        Scheduler scheduler(4, reserve);
        std::array<InstanceHandle, 4> instances{};
        for (size_t i = 0; i < instances.size(); ++i) {
            ASSERT_TRUE(
                scheduler
                    .Register(i + 1, static_cast<Band>(i), {}, &instances[i])
                    .ok());
            ASSERT_TRUE(scheduler.Enqueue(instances[i], {&Noop, nullptr}).ok());
        }
        size_t background = 0, wait = 0;
        for (size_t i = 0; i < 240; ++i) {
            ScheduledWork work;
            ASSERT_TRUE(scheduler.TryTake(&work));
            ++wait;
            if (work.instance_id == 4) {
                EXPECT_LE(wait, 3 * reserve + 1);
                wait = 0;
                ++background;
            }
            ASSERT_TRUE(scheduler.Complete(work.instance, 1, 1).ok());
            ASSERT_TRUE(
                scheduler.Enqueue(work.instance, {&Noop, nullptr}).ok());
        }
        EXPECT_EQ(background, 60u);
    }
}

TEST(SchedulerTest, BatchOrdersDeadlinesAndCountsRejectedAdmission) {
    Scheduler scheduler(2);
    InstanceHandle a, b;
    ASSERT_TRUE(scheduler.Register(1, Band::kNormal, {}, &a).ok());
    ASSERT_TRUE(scheduler.Register(2, Band::kNormal, {}, &b).ok());
    const ScheduledRequest requests[] = {{a, {&Noop, nullptr}, 20},
                                         {b, {&Noop, nullptr}, 10}};
    ASSERT_TRUE(scheduler.EnqueueBatch(requests, 2, 1).ok());
    ScheduledWork work;
    ASSERT_TRUE(scheduler.TryTake(&work));
    EXPECT_EQ(work.instance_id, 2u);
    ASSERT_TRUE(scheduler.Complete(work.instance, 1, 1).ok());
    ASSERT_TRUE(scheduler.TryTake(&work));
    ASSERT_TRUE(scheduler.Complete(work.instance, 1, 1).ok());
    for (size_t i = 0; i < Scheduler::kTasksPerInstance; ++i)
        ASSERT_TRUE(scheduler.Enqueue(a, {&Noop, nullptr}).ok());
    EXPECT_EQ(scheduler.EnqueueBatch(requests, 2, 2).code(),
              StatusCode::kBackpressure);
    EXPECT_EQ(scheduler.dropped_tasks(), 1u);
}

TEST(SchedulerTest,
     CancelPreservesInflightAndOtherSlotsAndRejectsStaleHandles) {
    Scheduler scheduler;
    InstanceHandle a, b;
    ASSERT_TRUE(scheduler.Register(1, Band::kNormal, {}, &a).ok());
    ASSERT_TRUE(scheduler.Register(2, Band::kNormal, {}, &b).ok());
    ScheduledTask task{[](void*, const Budget&) {}, nullptr};
    ASSERT_TRUE(scheduler.Enqueue(a, task).ok());
    ASSERT_TRUE(scheduler.Enqueue(b, task).ok());
    ASSERT_TRUE(scheduler.Cancel(a).ok());
    ScheduledWork work;
    ASSERT_TRUE(scheduler.TryTake(&work));
    EXPECT_EQ(work.instance_id, 2u);
    ASSERT_TRUE(scheduler.Enqueue(b, task).ok());
    ASSERT_TRUE(scheduler.Cancel(b).ok());
    EXPECT_TRUE(scheduler.IsInFlight(b));
    EXPECT_FALSE(scheduler.Unregister(b).ok());
    ASSERT_TRUE(scheduler.Complete(b, 0, 0).ok());
    EXPECT_FALSE(scheduler.TryTake(&work));
    EXPECT_EQ(scheduler.dropped_tasks(), 2u);
    ASSERT_TRUE(scheduler.Unregister(a).ok());
    InstanceHandle replacement;
    ASSERT_TRUE(scheduler.Register(3, Band::kNormal, {}, &replacement).ok());
    EXPECT_FALSE(scheduler.Cancel(a).ok());
    ASSERT_TRUE(scheduler.Enqueue(replacement, task).ok());
    ASSERT_TRUE(scheduler.TryTake(&work));
    EXPECT_EQ(work.instance_id, 3u);
    ASSERT_TRUE(scheduler.Complete(replacement, 0, 0).ok());
}

TEST(SchedulerTest, ConcurrentCancelAndCompleteLeaveSlotReusable) {
    Scheduler scheduler;
    InstanceHandle handle;
    ASSERT_TRUE(scheduler.Register(1, Band::kNormal, {}, &handle).ok());
    ScheduledTask task{[](void*, const Budget&) {}, nullptr};
    for (int n = 0; n < 64; ++n)
        ASSERT_TRUE(scheduler.Enqueue(handle, task).ok());
    ScheduledWork work;
    ASSERT_TRUE(scheduler.TryTake(&work));
    std::thread cancel([&] { EXPECT_TRUE(scheduler.Cancel(handle).ok()); });
    std::thread finish(
        [&] { EXPECT_TRUE(scheduler.Complete(handle, 0, 0).ok()); });
    cancel.join();
    finish.join();
    EXPECT_FALSE(scheduler.TryTake(&work));
    EXPECT_TRUE(scheduler.Unregister(handle).ok());
}

}  // namespace illuminator::core
