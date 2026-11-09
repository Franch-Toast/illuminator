// ============================================================================
// ManualClock — 可注入、可手动推进的单调时钟
// ============================================================================
//
// 测试插件/调度器时，依赖真实时间（sleep_for）会让用例变慢且不稳定。
// ManualClock 提供一个由测试完全控制的单调时间源：
//
//   ManualClock clock;
//   clock.Advance(std::chrono::seconds(1));
//   EXPECT_EQ(clock.Now(), start + 1s);
//
// 线程安全：Advance/Set/Now 都在互斥锁下操作，可用于多线程测试中
// 明确控制某个线程的时间视图。生产代码不应使用本类。
// ============================================================================

#pragma once

#include <chrono>
#include <mutex>

namespace illuminator {
namespace testing {

class ManualClock {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    ManualClock() : now_(TimePoint{}) {}

    // 当前单调时间（测试推进后的值）。
    TimePoint Now() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return now_;
    }

    // 向前推进时间；duration 必须非负。
    void Advance(Duration delta) {
        std::lock_guard<std::mutex> lock(mutex_);
        now_ += delta;
    }

    // 直接设置时间点，便于构造绝对时间断言。
    void Set(TimePoint tp) {
        std::lock_guard<std::mutex> lock(mutex_);
        now_ = tp;
    }

private:
    mutable std::mutex mutex_;
    TimePoint now_;
};

}  // namespace testing
}  // namespace illuminator
