// ThreadPool 单元测试：验证构造/提交/排队/异常安全/析构同步等行为。

#include "core/threading/thread_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace illuminator {
namespace {

// 基本构造与析构：合法线程数下应能正常创建并在作用域结束时销毁。
TEST(ThreadPoolTest, ConstructsAndDestructsCleanly) {
    ThreadPool pool(2, "ut-pool");
    EXPECT_EQ(pool.NumThreads(), 2u);
    EXPECT_EQ(pool.PendingTasks(), 0u);
}

// Submit 单任务：future.get() 应得到与任务返回值一致的结果。
TEST(ThreadPoolTest, SubmitReturnsFutureWithResult) {
    ThreadPool pool(2);
    auto fut = pool.Submit([](int a, int b) { return a + b; }, 19, 23);
    EXPECT_EQ(fut.get(), 42);
    EXPECT_EQ(pool.PendingTasks(), 0u);
}

// 多任务并行：多枚 future 均完成且结果符合预期。
TEST(ThreadPoolTest, SubmitRunsMultipleTasksInParallel) {
    constexpr int kTasks = 32;
    ThreadPool pool(4);
    std::vector<std::future<int>> futs;
    futs.reserve(kTasks);
    for (int i = 0; i < kTasks; ++i) {
        futs.push_back(pool.Submit([i] { return i * i; }));
    }
    for (int i = 0; i < kTasks; ++i) {
        EXPECT_EQ(futs[i].get(), i * i);
    }
}

// PendingTasks：仅统计队列中尚未被工作线程取走的任务数。
TEST(ThreadPoolTest, PendingTasksReflectsQueuedWork) {
    ThreadPool pool(1);

    auto slow_done = pool.Submit([]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        return 0;
    });

    // 独占单工作线程后即可快速堆积队列。
    std::vector<std::future<void>> holders;
    for (int i = 0; i < 8; ++i) {
        holders.push_back(pool.Submit([] {}));
    }

    EXPECT_GE(pool.PendingTasks(), 4u);  // 至少部分任务仍待在队列内

    slow_done.wait();
    for (auto& h : holders) {
        h.wait();
    }

    EXPECT_EQ(pool.PendingTasks(), 0u);
}

// NumThreads：与构造参数一致（0 线程时实现会提升到 1）。
TEST(ThreadPoolTest, NumThreadsMatchesConstructor) {
    ThreadPool pool(5, "workers");
    EXPECT_EQ(pool.NumThreads(), 5u);
    ThreadPool single(1);
    EXPECT_EQ(single.NumThreads(), 1u);
}

// 任务抛出异常：异常应保存在 packaged_task/future
// 中，且工作线程继续服务后续任务。
TEST(ThreadPoolTest, TaskExceptionDoesNotKillWorkerThreads) {
    ThreadPool pool(2);
    auto bad = pool.Submit([]() -> int {
        throw std::runtime_error("expected");
        return 0;
    });
    EXPECT_THROW(static_cast<void>(bad.get()), std::runtime_error);

    std::atomic<bool> done{false};
    auto good = pool.Submit([&done] {
        done.store(true, std::memory_order_release);
        return 7;
    });
    EXPECT_EQ(good.get(), 7);
    EXPECT_TRUE(done.load(std::memory_order_acquire));
}

// 析构：在仍有“执行中”任务时销毁线程池，应阻塞直到任务结束，future
// 仍可取到结果。
TEST(ThreadPoolTest, DestructorWaitsForInFlightTasks) {
    std::promise<void> started;
    std::promise<void> unblock;
    std::future<void> unblock_fut = unblock.get_future();
    std::future<int> result_fut;

    {
        ThreadPool pool(1);
        result_fut = pool.Submit([&] {
            started.set_value();
            unblock_fut.wait();
            return 42;
        });
        started.get_future().wait();
        unblock.set_value();
    }

    EXPECT_EQ(result_fut.get(), 42);
}

// 单线程池：任务按提交顺序串行执行，可使用非原子共享状态验证顺序。
TEST(ThreadPoolTest, SingleThreadPoolExecutesTasksSerially) {
    ThreadPool pool(1);
    std::string order;
    std::mutex mu;

    auto a = pool.Submit([&] {
        std::lock_guard<std::mutex> lock(mu);
        order.push_back('A');
        return 0;
    });
    auto b = pool.Submit([&] {
        std::lock_guard<std::mutex> lock(mu);
        order.push_back('B');
        return 0;
    });
    auto c = pool.Submit([&] {
        std::lock_guard<std::mutex> lock(mu);
        order.push_back('C');
        return 0;
    });

    a.wait();
    b.wait();
    c.wait();
    EXPECT_EQ(order, "ABC");
}

// 轮询等待条件成立（仅测试内部使用，避免依赖固定 sleep 时长）。
template <typename Pred>
bool WaitUntil(Pred pred,
               std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred())
            return true;
        std::this_thread::yield();
    }
    return pred();
}

// 条目上限：队列满时 TrySubmit 返回 kFull，而不是无界堆积。
TEST(ThreadPoolTest, QueueItemLimitRejectsWithFull) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_queue_items = 1;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();

    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);

    EXPECT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kAccepted);
    EXPECT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kFull);

    release.set_value();
    blocker.wait();
    EXPECT_TRUE(WaitUntil([&] { return pool.PendingTasks() == 0; }));
}

// 字节上限：按 TaskCost.bytes 记账，超额提交被拒绝。
TEST(ThreadPoolTest, ByteLimitRejectsWithFull) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_queue_bytes = 100;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();

    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);

    EXPECT_EQ(pool.TrySubmit([] {}, ThreadPool::TaskCost{1, 60}),
              ThreadPool::SubmitResult::kAccepted);
    EXPECT_EQ(pool.TrySubmit([] {}, ThreadPool::TaskCost{1, 60}),
              ThreadPool::SubmitResult::kFull);

    release.set_value();
    blocker.wait();
    EXPECT_TRUE(WaitUntil([&] { return pool.PendingTasks() == 0; }));
}

// 在途上限：已达上限时新任务被拒绝，任务完成后恢复受理。
TEST(ThreadPoolTest, InFlightLimitRejectsAndRecovers) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_in_flight = 1;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();

    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);
    EXPECT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kFull);

    release.set_value();
    blocker.wait();
    EXPECT_TRUE(WaitUntil([&] { return pool.GetStats().in_flight == 0; }));
    EXPECT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kAccepted);
    EXPECT_TRUE(WaitUntil([&] { return pool.PendingTasks() == 0; }));
}

// Close：拒绝新任务但继续执行已接受任务，完成后 worker 退出。
TEST(ThreadPoolTest, CloseRejectsNewWorkButDrainsAccepted) {
    ThreadPool::Options options;
    options.threads = 1;
    ThreadPool pool(options);

    std::atomic<int> executed{0};
    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();

    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
        executed.fetch_add(1);
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);

    ASSERT_EQ(pool.TrySubmit([&] { executed.fetch_add(1); }),
              ThreadPool::SubmitResult::kAccepted);
    pool.Close();
    EXPECT_EQ(pool.TrySubmit([&] {}), ThreadPool::SubmitResult::kClosing);
    EXPECT_TRUE(pool.IsClosing());

    release.set_value();
    blocker.wait();
    // 队列为空只代表 worker 已取出任务；关闭后必须等待在途任务完成。
    pool.DrainAndStop();
    EXPECT_EQ(executed.load(), 2);
}

// CancelPending：未开始的任务被取消并回调 executed=false；已开始的任务完成。
TEST(ThreadPoolTest, CancelPendingNotifiesCancelledTasks) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_queue_items = 8;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();

    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);

    std::atomic<bool> done_executed{true};
    std::atomic<bool> done_called{false};
    ASSERT_EQ(pool.TrySubmit([] {}, ThreadPool::TaskCost{},
                             [&](bool executed) {
                                 done_executed.store(executed);
                                 done_called.store(true);
                             }),
              ThreadPool::SubmitResult::kAccepted);

    pool.CancelPending();
    EXPECT_TRUE(done_called.load());
    EXPECT_FALSE(done_executed.load());
    EXPECT_EQ(pool.GetStats().cancelled, 1u);
    EXPECT_EQ(pool.PendingTasks(), 0u);

    release.set_value();
    blocker.wait();
}

// 容量等待：池满时登记 waiter，容量释放后按 FIFO 回调，重新提交成功。
TEST(ThreadPoolTest, WaiterIsWokenWhenCapacityIsReleased) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_queue_items = 1;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();
    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);
    ASSERT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kAccepted);

    std::promise<void> woken;
    ThreadPool::WaiterId waiter_id = 0;
    auto result = pool.TrySubmitOrWait([] {}, ThreadPool::TaskCost{}, nullptr,
                                       [&] { woken.set_value(); }, &waiter_id);
    EXPECT_EQ(result, ThreadPool::SubmitResult::kFull);
    EXPECT_NE(waiter_id, 0u);
    EXPECT_EQ(pool.GetStats().waiters, 1u);

    release.set_value();
    blocker.wait();
    ASSERT_EQ(woken.get_future().wait_for(std::chrono::seconds(2)),
              std::future_status::ready);

    // 容量已释放（队列与在途都清空），重新提交应成功。
    EXPECT_TRUE(WaitUntil([&] {
        auto stats = pool.GetStats();
        return stats.queued_items == 0 && stats.in_flight == 0;
    }));
    EXPECT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kAccepted);
    EXPECT_TRUE(WaitUntil([&] {
        auto stats = pool.GetStats();
        return stats.queued_items == 0 && stats.in_flight == 0;
    }));
}

// CancelWaiter：撤销后容量释放不再触发回调。
TEST(ThreadPoolTest, CancelWaiterSuppressesWakeup) {
    ThreadPool::Options options;
    options.threads = 1;
    options.max_queue_items = 1;
    ThreadPool pool(options);

    std::promise<void> started;
    std::promise<void> release;
    auto release_fut = release.get_future().share();
    auto blocker = pool.Submit([&] {
        started.set_value();
        release_fut.wait();
    });
    ASSERT_TRUE(started.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready);
    ASSERT_EQ(pool.TrySubmit([] {}), ThreadPool::SubmitResult::kAccepted);

    std::atomic<int> wake_count{0};
    ThreadPool::WaiterId waiter_id = 0;
    ASSERT_EQ(
        pool.TrySubmitOrWait([] {}, ThreadPool::TaskCost{}, nullptr,
                             [&] { wake_count.fetch_add(1); }, &waiter_id),
        ThreadPool::SubmitResult::kFull);
    pool.CancelWaiter(waiter_id);
    EXPECT_EQ(pool.GetStats().waiters, 0u);

    release.set_value();
    blocker.wait();
    EXPECT_TRUE(WaitUntil([&] { return pool.PendingTasks() == 0; }));
    EXPECT_EQ(wake_count.load(), 0);
}

}  // namespace
}  // namespace illuminator
