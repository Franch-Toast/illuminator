#include "src/core/thread_pool.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

#include "src/abi/il_plugin.h"

namespace illuminator::core {

namespace {
void Increment(void* context) {
    static_cast<std::atomic<uint32_t>*>(context)->fetch_add(
        1, std::memory_order_relaxed);
}
}  // namespace

TEST(ThreadPoolTest, RunsQueuedTasksAndDrainsBeforeStopReturns) {
    ThreadPool pool(2, 8);
    ASSERT_TRUE(pool.Start().ok());
    std::atomic<uint32_t> completed{0};
    for (uint32_t index = 0; index < 6; ++index) {
        Status status =
            Status::Error(StatusCode::kBackpressure, "retry submission");
        for (uint32_t attempt = 0; attempt < 10000 && !status.ok(); ++attempt) {
            status = pool.Submit(PoolTask{&Increment, &completed});
            if (!status.ok() && status.code() == StatusCode::kBackpressure)
                std::this_thread::yield();
        }
        ASSERT_TRUE(status.ok());
    }
    pool.Stop();
    EXPECT_EQ(completed.load(std::memory_order_relaxed), 6u);
}

TEST(ThreadPoolTest, CapabilityRoutingNeverFallsBackToCompute) {
    ThreadPool compute(1, 4, PoolKind::kCompute),
        blocking(1, 4, PoolKind::kBlocking);
    std::atomic<uint32_t> completed{0};
    const PoolTask task{&Increment, &completed};
    const auto submit = [&](uint64_t capabilities) {
        Status status =
            Status::Error(StatusCode::kBackpressure, "retry submission");
        for (size_t attempt = 0; attempt < 10000; ++attempt) {
            status = RouteStep(capabilities, task, compute, blocking);
            if (status.code() != StatusCode::kBackpressure)
                return status;
            std::this_thread::yield();
        }
        return status;
    };
    EXPECT_EQ(PoolForCapabilities(IL_CAP_PULL_STEP), PoolKind::kCompute);
    EXPECT_EQ(PoolForCapabilities(IL_CAP_PULL_STEP | IL_CAP_BLOCKING_STEP),
              PoolKind::kBlocking);
    ASSERT_TRUE(compute.Start().ok());
    // Blocking pool stopped: an accidental fallback would execute the task.
    EXPECT_EQ(RouteStep(IL_CAP_BLOCKING_STEP, task, compute, blocking).code(),
              StatusCode::kState);
    ASSERT_TRUE(submit(IL_CAP_PULL_STEP).ok());
    compute.Stop();
    EXPECT_EQ(completed.load(), 1u);
    ASSERT_TRUE(blocking.Start().ok());
    ASSERT_TRUE(submit(IL_CAP_BLOCKING_STEP).ok());
    blocking.Stop();
    EXPECT_EQ(completed.load(), 2u);
}

}  // namespace illuminator::core
