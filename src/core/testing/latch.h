// ============================================================================
// 测试同步原语：Latch / Gate / BlockingGate
// ============================================================================
//
// 并发测试不应靠 sleep 猜时序。下面三个小工具用于显式控制执行顺序：
//
//   Latch        — 倒计数闩锁：Wait() 阻塞到 CountDown() 次数达到预期。
//   Gate         — 布尔门：Open()/Close() 控制 WaitOpen() 是否返回。
//   BlockingGate — 门 + 唤醒计数，便于断言“确实有任务被挡在这里”。
//
// 它们只用于测试和手动执行器，不进入生产热路径。
// ============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace illuminator {
namespace testing {

// 倒计数闩锁（类似 Java CountDownLatch）。
class Latch {
public:
    explicit Latch(std::size_t count) : count_(count) {}

    // 计数减一；降至 0 时唤醒所有等待者。
    void CountDown() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ > 0 && --count_ == 0) {
            cv_.notify_all();
        }
    }

    // 等待计数归零。返回 false 表示超时。
    bool Wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return count_ == 0; });
        return true;
    }

    template <typename Rep, typename Period>
    bool WaitFor(std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [this] { return count_ == 0; });
    }

    std::size_t count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::size_t count_;
};

// 布尔门：Close 后 WaitOpen 阻塞，Open 后放行；再次 Close 会重新阻塞。
class Gate {
public:
    Gate() : open_(false) {}

    void Open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        cv_.notify_all();
    }

    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = false;
    }

    bool IsOpen() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return open_;
    }

    void WaitOpen() {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return open_; });
    }

    template <typename Rep, typename Period>
    bool WaitOpenFor(std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [this] { return open_; });
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool open_;
};

// 带进入计数的门：测试可以等待“至少有一个执行者被挡住”，
// 再打开门验证它继续执行，避免 sleep 竞态。
class BlockingGate {
public:
    // 进入并阻塞，直到 Open() 被调用。
    void EnterAndWait() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++entered_;
        }
        cv_.notify_all();

        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this] { return open_; });
    }

    void Open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        cv_.notify_all();
    }

    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = false;
    }

    // 等待至少 count 个执行者进入（返回 false 表示超时）。
    template <typename Rep, typename Period>
    bool WaitEntered(std::size_t count,
                     std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout,
                            [this, count] { return entered_ >= count; });
    }

    std::size_t entered() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entered_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::size_t entered_ = 0;
    bool open_ = false;
};

}  // namespace testing
}  // namespace illuminator
