// ============================================================================
// Illuminator TimerWheel — EventLoop 的薄兼容包装
// ============================================================================
//
// 历史实现直接使用 timerfd + epoll + eventfd，并通过独立线程运行。
// 架构调整后，定时器能力统一由 EventLoop 提供，TimerWheel 只保留原有
// AddRepeating / AddOnce / Cancel / Start / Stop 接口，便于现有插件
// （如 PidManager）平滑迁移。
//
// 语义保持：
//   - ID 从 1 开始（修复旧实现从 0 开始与哨兵值冲突的问题）；
//   - Cancel 后不再触发；重复定时器保持固定周期；
//   - Stop 后不再执行回调；重复 Stop 安全；
//   - FiresTotal 累计实际执行的回调次数；ActiveTimers 反映未触发/未取消
//     的定时器数量。
//
// 回调在 EventLoop 事件线程执行，必须快速返回，只做 dispatch/通知，
// 不得执行采集或写入等阻塞操作。
// ============================================================================

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_set>

#include "core/common/logging.h"
#include "core/engine/event_loop.h"

namespace illuminator {

class TimerWheel {
public:
    using Callback = std::function<void()>;

    TimerWheel() : loop_(CreatePlatformEventLoop()) {
        if (!loop_) {
            IL_ERROR("TimerWheel: no platform event loop available");
        }
    }

    ~TimerWheel() { Stop(); }

    TimerWheel(const TimerWheel&) = delete;
    TimerWheel& operator=(const TimerWheel&) = delete;

    // 注册周期性定时器，返回定时器 ID（0 表示失败）。
    uint32_t AddRepeating(std::chrono::milliseconds interval, Callback cb) {
        if (!loop_) return 0;
        uint32_t id = 0;
        auto result = loop_->AddRepeating(
            std::chrono::duration_cast<std::chrono::nanoseconds>(interval),
            [this, cb = std::move(cb)]() mutable {
                fires_total_.fetch_add(1, std::memory_order_relaxed);
                if (cb) cb();
            });
        if (!result.ok()) return 0;
        id = static_cast<uint32_t>(result.value());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_.insert(id);
        }
        return id;
    }

    // 注册一次性定时器，返回定时器 ID（0 表示失败）。
    uint32_t AddOnce(std::chrono::milliseconds delay, Callback cb) {
        if (!loop_) return 0;
        // 回调需要知道自己的 ID 才能在触发后从 active_ 中移除；
        // 用一个共享槽位在注册完成后回填。
        auto holder = std::make_shared<std::atomic<uint32_t>>(0);
        auto result = loop_->AddTimer(
            std::chrono::duration_cast<std::chrono::nanoseconds>(delay),
            [this, holder, cb = std::move(cb)]() mutable {
                fires_total_.fetch_add(1, std::memory_order_relaxed);
                if (cb) cb();
                uint32_t fired_id = holder->load();
                if (fired_id != 0) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    active_.erase(fired_id);
                }
            });
        if (!result.ok()) return 0;
        const uint32_t id = static_cast<uint32_t>(result.value());
        holder->store(id);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_.insert(id);
        }
        return id;
    }

    // 取消定时器；之后不再触发。
    void Cancel(uint32_t timer_id) {
        if (!loop_ || timer_id == 0) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_.erase(timer_id);
        }
        auto status = loop_->CancelTimer(static_cast<EventLoop::Handle>(timer_id));
        if (!status.ok()) {
            IL_WARN("TimerWheel: cancel timer {} failed: {}",
                    timer_id, status.ToString());
        }
    }

    void Start() {
        if (!loop_) return;
        auto status = loop_->Start();
        if (status.ok()) {
            IL_INFO("TimerWheel started");
        } else if (status.code() != StatusCode::kAlreadyExists) {
            IL_ERROR("TimerWheel start failed: {}", status.ToString());
        }
    }

    void Stop() {
        if (!loop_) return;
        // 只在确实停止一个运行中的循环时记录日志。析构阶段再次 Stop 时
        // spdlog 可能已先于本对象销毁，避免在静态析构顺序中访问已释放 logger。
        const bool was_running = loop_->IsRunning();
        loop_->Stop();
        std::lock_guard<std::mutex> lock(mutex_);
        active_.clear();
        if (was_running) {
            IL_INFO("TimerWheel stopped ({} timers fired total)",
                    fires_total_.load(std::memory_order_relaxed));
        }
    }

    // 当前未触发/未取消的定时器数量。
    size_t ActiveTimers() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return active_.size();
    }

    uint64_t FiresTotal() const {
        return fires_total_.load(std::memory_order_relaxed);
    }

    // 暴露底层事件循环，供 eBPF ring buffer 等 fd 监听复用同一个事件线程。
    // 返回的指针在 TimerWheel 生命周期内有效；调用方不得接管所有权。
    EventLoop* GetEventLoop() { return loop_.get(); }

private:
    std::unique_ptr<EventLoop> loop_;
    mutable std::mutex mutex_;
    std::unordered_set<uint32_t> active_;
    std::atomic<uint64_t> fires_total_{0};
};

}  // namespace illuminator
