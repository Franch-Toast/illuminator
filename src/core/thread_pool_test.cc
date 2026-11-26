#include "src/core/thread_pool.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

namespace illuminator::core {

namespace {
void Increment(void* context) {
  static_cast<std::atomic<uint32_t>*>(context)->fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

TEST(ThreadPoolTest, RunsQueuedTasksAndDrainsBeforeStopReturns) {
  ThreadPool pool(2, 8);
  ASSERT_TRUE(pool.Start().ok());
  std::atomic<uint32_t> completed{0};
  for (uint32_t index = 0; index < 6; ++index) {
    Status status = Status::Error(StatusCode::kBackpressure, "retry submission");
    for (uint32_t attempt = 0; attempt < 10000 && !status.ok(); ++attempt) {
      status = pool.Submit(PoolTask{&Increment, &completed});
      if (!status.ok() && status.code() == StatusCode::kBackpressure) std::this_thread::yield();
    }
    ASSERT_TRUE(status.ok());
  }
  pool.Stop();
  EXPECT_EQ(completed.load(std::memory_order_relaxed), 6u);
}

}  // namespace illuminator::core
