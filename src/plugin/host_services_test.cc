#include "src/plugin/host_services.h"

#include <gtest/gtest.h>

#include <thread>

#include "src/plugin/unload_policy.h"
#include "src/testkit/manual_clock.h"
#include "src/testkit/scripted_reactor.h"

namespace illuminator::plugin {
namespace {

TEST(HostServicesTest, WakeupPostsToHostAndCancelFencesFurtherNotifications) {
    testkit::ManualClock clock;
    testkit::ScriptedReactor reactor(clock);
    data::BatchPool pool;
    data::SeriesRegistry registry;
    size_t notifications = 0;
    core::PostTask task([](void* p, uint32_t) { ++*static_cast<size_t*>(p); },
                        &notifications);
    HostServices::Hooks hooks;
    hooks.wakeup = [&](uint32_t id) {
        EXPECT_EQ(id, 1u);
        EXPECT_TRUE(reactor.Post(&task).ok());
    };
    hooks.cancel_all = [&](uint32_t) {
        reactor.DrainPosted();
        return true;
    };
    HostServices host(clock, pool, registry.make_instance(1), std::move(hooks));
    int instance = 0;
    host.bind(&instance);
    std::thread producer([&] { host.abi().wakeup(host.abi().ctx, &instance); });
    producer.join();
    EXPECT_EQ(notifications, 0u);
    reactor.DrainPosted();
    EXPECT_EQ(notifications, 1u);
    EXPECT_EQ(host.wakeup_requests(), 1u);
    ASSERT_TRUE(host.cancel_all());
    host.abi().wakeup(host.abi().ctx, &instance);
    EXPECT_EQ(host.dropped_wakeups(), 1u);
    reactor.DrainPosted();
    EXPECT_EQ(notifications, 1u);
}

TEST(HostServicesTest, CancelFenceCanDrainCallbackThatAttemptsWakeup) {
    testkit::ManualClock clock;
    testkit::ScriptedReactor reactor(clock);
    data::BatchPool pool;
    data::SeriesRegistry registry;
    struct Context {
        HostServices* host = nullptr;
        int instance = 0;
    } context;
    core::PostTask task(
        [](void* p, uint32_t) {
            auto& ctx = *static_cast<Context*>(p);
            ctx.host->abi().wakeup(ctx.host->abi().ctx, &ctx.instance);
        },
        &context);
    HostServices::Hooks hooks;
    hooks.wakeup = [&](uint32_t) { EXPECT_TRUE(reactor.Post(&task).ok()); };
    hooks.cancel_all = [&](uint32_t) {
        reactor.DrainPosted();
        return true;
    };
    HostServices host(clock, pool, registry.make_instance(1), std::move(hooks));
    context.host = &host;
    host.bind(&context.instance);
    host.abi().wakeup(host.abi().ctx, &context.instance);
    ASSERT_TRUE(host.cancel_all());
    EXPECT_EQ(host.wakeup_requests(), 1u);
    EXPECT_EQ(host.dropped_wakeups(), 1u);
}

TEST(HostServicesTest, TwoInstancesInSeparatePoolsShareProcessByteLimit) {
    testkit::ManualClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool_a(2, 128, {100, 1000, 48});
    data::BatchPool pool_b(2, 128, {100, 1000, 48});
    std::vector<data::BatchPool::Batch> batches;
    HostServices::Hooks hooks;
    hooks.batch = [&](data::BatchPool::Batch batch) {
        batches.push_back(std::move(batch));
    };
    HostServices a(clock, pool_a, registry.make_instance(1), hooks);
    HostServices b(clock, pool_b, registry.make_instance(2), hooks);
    const auto commit_empty = [](HostServices& host) {
        int instance = 0;
        data::BatchBuilder::Call call(host.builder(), &instance, {});
        void* batch = nullptr;
        const auto begin =
            host.abi().batch_begin(host.abi().ctx, &instance, 128, &batch);
        if (begin.code != IL_OK)
            return begin.code;
        return host.abi().batch_commit(host.abi().ctx, batch).code;
    };
    ASSERT_EQ(commit_empty(a), IL_OK);  // 32-byte batch header.
    EXPECT_EQ(commit_empty(b), IL_ERR_BACKPRESSURE);
    EXPECT_EQ(b.builder().dropped(), 1u);
    EXPECT_EQ(batches.size(), 1u);
    batches.clear();
    EXPECT_EQ(commit_empty(b), IL_OK);
}

TEST(HostServicesTest, ArenaTrackingIncludesUncommittedAndUnconsumedBatches) {
    testkit::ManualClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool;
    std::vector<data::BatchPool::Batch> batches;
    HostServices::Hooks hooks;
    hooks.batch = [&](data::BatchPool::Batch batch) {
        batches.push_back(std::move(batch));
    };
    HostServices host(clock, pool, registry.make_instance(1), hooks);
    UnloadFacts facts;
    facts.grace_elapsed = true;
    const UnloadPolicy policy(UnloadMode::kAuto);
    int instance = 0;
    {
        data::BatchBuilder::Call call(host.builder(), &instance, {});
        void* batch = nullptr;
        ASSERT_EQ(
            host.abi().batch_begin(host.abi().ctx, &instance, 128, &batch).code,
            IL_OK);
        EXPECT_EQ(host.arenas_in_use(), 1u);
        facts.arenas_released = host.arenas_in_use() == 0;
        EXPECT_EQ(policy.decide(facts).action, UnloadAction::kQuarantine);
        EXPECT_EQ(policy.decide(facts).reason, kArena);
        ASSERT_EQ(host.abi().batch_commit(host.abi().ctx, batch).code, IL_OK);
        EXPECT_EQ(host.arenas_in_use(), 1u);
    }
    batches.clear();
    EXPECT_EQ(host.arenas_in_use(), 0u);
    facts.arenas_released = host.arenas_in_use() == 0;
    EXPECT_EQ(policy.decide(facts).action, UnloadAction::kClose);
    host.detach_series();
    EXPECT_TRUE(host.arena_lifetime().expired());
}

TEST(HostServicesTest, AbandonedBatchIsAbortedAtCallBoundary) {
    testkit::ManualClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool;
    HostServices host(clock, pool, registry.make_instance(1), {});
    int instance = 0;
    {
        data::BatchBuilder::Call call(host.builder(), &instance, {});
        void* batch = nullptr;
        ASSERT_EQ(
            host.abi().batch_begin(host.abi().ctx, &instance, 128, &batch).code,
            IL_OK);
        EXPECT_EQ(host.arenas_in_use(), 1u);
    }
    EXPECT_EQ(host.arenas_in_use(), 0u);
    EXPECT_EQ(pool.checked_out(), 0u);
}

}  // namespace
}  // namespace illuminator::plugin
