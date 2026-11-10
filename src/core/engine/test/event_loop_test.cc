// EventLoop 单元测试：定时器、跨线程投递、fd 监听、撤销与停止语义。
//
// 测试尽量使用 promise/future 同步，不依赖固定 sleep 猜测事件线程时序。

#include "core/engine/event_loop.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

namespace illuminator {
namespace {

using namespace std::chrono_literals;

std::unique_ptr<EventLoop> MakeLoop() {
    auto loop = CreatePlatformEventLoop();
    EXPECT_NE(loop, nullptr);
    return loop;
}

TEST(EventLoopTest, StartsAndStops) {
    auto loop = MakeLoop();
    ASSERT_NE(loop, nullptr);
    EXPECT_FALSE(loop->IsRunning());
    ASSERT_TRUE(loop->Start().ok());
    EXPECT_TRUE(loop->IsRunning());
    EXPECT_FALSE(loop->Start().ok());  // 重复 Start 返回错误
    ASSERT_TRUE(loop->Stop().ok());
    EXPECT_FALSE(loop->IsRunning());
    ASSERT_TRUE(loop->Stop().ok());  // 重复 Stop 是 no-op
}

TEST(EventLoopTest, PostRunsOnEventThreadAndPreservesOrder) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());

    const auto caller = std::this_thread::get_id();
    std::atomic<bool> same_thread{false};
    std::promise<void> done;
    std::string order;

    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(loop->Post([&, i] {
                            if (std::this_thread::get_id() != caller)
                                same_thread = true;
                            order.push_back(static_cast<char>('a' + i));
                            if (i == 2)
                                done.set_value();
                        })
                        .ok());
    }

    ASSERT_EQ(done.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_TRUE(same_thread.load());
    EXPECT_EQ(order, "abc");
    loop->Stop();
}

TEST(EventLoopTest, OneShotTimerFiresOnceAndCancelSuppresses) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());

    std::atomic<int> fires{0};
    std::promise<void> fired;
    auto id = loop->AddTimer(5ms, [&] {
        fires.fetch_add(1);
        fired.set_value();
    });
    ASSERT_TRUE(id.ok());
    EXPECT_GE(id.value(), 1u);  // 句柄从 1 开始

    ASSERT_EQ(fired.get_future().wait_for(2s), std::future_status::ready);

    // 已取消的定时器不会再触发。
    auto cancelled = loop->AddTimer(20ms, [&] { fires.fetch_add(1); });
    ASSERT_TRUE(cancelled.ok());
    ASSERT_TRUE(loop->CancelTimer(cancelled.value()).ok());

    std::promise<void> sync;
    ASSERT_TRUE(loop->Post([&] { sync.set_value(); }).ok());
    ASSERT_EQ(sync.get_future().wait_for(2s), std::future_status::ready);
    // 再投递一次，确保超过 20ms 的时间窗口已经过去。
    std::this_thread::sleep_for(40ms);
    std::promise<void> after;
    ASSERT_TRUE(loop->Post([&] { after.set_value(); }).ok());
    ASSERT_EQ(after.get_future().wait_for(2s), std::future_status::ready);

    EXPECT_EQ(fires.load(), 1);
    loop->Stop();
}

TEST(EventLoopTest, RepeatingTimerCanCancelItself) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());

    auto handle = std::make_shared<std::atomic<EventLoop::Handle>>(0);
    std::atomic<int> fires{0};
    std::promise<void> reached_three;

    auto id = loop->AddRepeating(2ms, [&, handle] {
        int n = fires.fetch_add(1) + 1;
        if (n == 3) {
            ASSERT_TRUE(loop->CancelTimer(handle->load()).ok());
            reached_three.set_value();
        }
    });
    ASSERT_TRUE(id.ok());
    handle->store(id.value());

    ASSERT_EQ(reached_three.get_future().wait_for(2s),
              std::future_status::ready);
    // 取消后等待一个完整周期，确认不再触发。
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(fires.load(), 3);
    loop->Stop();
}

TEST(EventLoopTest, StopSuppressesPendingTimers) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());

    std::atomic<bool> fired{false};
    auto id = loop->AddTimer(200ms, [&] { fired = true; });
    ASSERT_TRUE(id.ok());
    ASSERT_TRUE(loop->Stop().ok());

    std::this_thread::sleep_for(250ms);
    EXPECT_FALSE(fired.load());
}

TEST(EventLoopTest, WatchPipeDeliversReadableAndUnwatchStopsCallbacks) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);

    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());

    std::atomic<int> callbacks{0};
    std::promise<void> first;
    EventLoop::Handle watch = 0;
    ASSERT_TRUE(
        loop->Watch(&watch, fds[0], EventBits::kReadable,
                    [&](EventBits bits) {
                        EXPECT_TRUE(HasEvent(bits, EventBits::kReadable));
                        char buf[8];
                        ssize_t ignored = read(fds[0], buf, sizeof(buf));
                        (void)ignored;
                        if (callbacks.fetch_add(1) == 0) {
                            first.set_value();
                        }
                    })
            .ok());
    EXPECT_GE(watch, 1u);

    char byte = 'x';
    ASSERT_EQ(write(fds[1], &byte, 1), 1);
    ASSERT_EQ(first.get_future().wait_for(2s), std::future_status::ready);

    // 撤销后写入 fd 不应再触发回调。用 Post 作为时序屏障。
    ASSERT_TRUE(loop->Unwatch(watch).ok());
    ASSERT_EQ(write(fds[1], &byte, 1), 1);
    std::promise<void> after_unwatch;
    ASSERT_TRUE(loop->Post([&] { after_unwatch.set_value(); }).ok());
    ASSERT_EQ(after_unwatch.get_future().wait_for(2s),
              std::future_status::ready);

    EXPECT_EQ(callbacks.load(), 1);

    loop->Stop();
    close(fds[0]);
    close(fds[1]);
}

TEST(EventLoopTest, UnwatchUnknownHandleReturnsNotFound) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());
    auto status = loop->Unwatch(12345);
    EXPECT_EQ(status.code(), StatusCode::kNotFound);
    loop->Stop();
}

TEST(EventLoopTest, PostAfterStopIsRejected) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());
    ASSERT_TRUE(loop->Stop().ok());
    auto status = loop->Post([] {});
    EXPECT_EQ(status.code(), StatusCode::kUnavailable);
}

TEST(EventLoopTest, CancelWaitsForEnteredTimerCallback) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    auto timer = loop->AddTimer(1ms, [&] {
        entered.set_value();
        released.wait();
    });
    ASSERT_TRUE(timer.ok());
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    auto cancelled = std::async(std::launch::async,
                                [&] { return loop->CancelTimer(*timer); });
    EXPECT_EQ(cancelled.wait_for(10ms), std::future_status::timeout);
    release.set_value();
    EXPECT_TRUE(cancelled.get().ok());
    EXPECT_TRUE(loop->Stop().ok());
}
TEST(EventLoopTest, ConcurrentStopsJoinOnceAndAllowRestart) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());
    auto first = std::async(std::launch::async, [&] { return loop->Stop(); });
    auto second = std::async(std::launch::async, [&] { return loop->Stop(); });
    EXPECT_TRUE(first.get().ok());
    EXPECT_TRUE(second.get().ok());
    EXPECT_TRUE(loop->Start().ok());
    EXPECT_TRUE(loop->Stop().ok());
}
TEST(EventLoopTest, LoopThreadStopCanBeJoinedExternally) {
    auto loop = MakeLoop();
    ASSERT_TRUE(loop->Start().ok());
    std::promise<Status> stopped;
    auto result = stopped.get_future();
    ASSERT_TRUE(loop->Post([&] { stopped.set_value(loop->Stop()); }).ok());
    ASSERT_EQ(result.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(result.get().code(), StatusCode::kWouldBlock);
    EXPECT_TRUE(loop->Stop().ok());
    EXPECT_TRUE(loop->Start().ok());
    EXPECT_TRUE(loop->Stop().ok());
}

}  // namespace
}  // namespace illuminator
