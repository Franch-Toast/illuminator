// ============================================================================
// Illuminator AsyncChannel — 有界、可等待、数据/控制分离的异步通道
// ============================================================================
//
// AsyncChannel 是生产者（Source/Processor/回调）与消费者（任务调度器）之间
// 的传输通道，承载 std::variant<DataBatchPtr, FlushSentinel> 两类消息。
//
// 核心设计：
// ==========
// 1. 事件多态
//    - DataBatchPtr：正常数据批次
//    - FlushSentinel：刷盘/刷新信号（控制消息）
//
// 2. 数据与控制分离
//    数据条目受 capacity / max_bytes 双重预算约束；控制消息使用独立的
//    积压上限，不占用数据额度，也不会为了腾空间而驱逐数据。这样即使数据
//    队列已满，FlushSentinel 仍然可以可靠送达。
//
// 3. 字节预算
//    仅按条目数限制无法反映 DataBatch 内 Arena 的真实内存（默认首块
//    64 KiB）。TryEnqueue 可显式传入字节成本，缺省使用 RetainedBytes()；
//    通道按“已入队未出队”的数据字节记账，供 ResourceLimiter/AsyncChannel
//    做内存准入。
//
// 4. 事件通知而非轮询
//    入队成功后调用 SetOnDataAvailable 注册的回调，任务调度器据此把实例
//    放入待处理队列；Dequeue 使用 condition_variable 等待，不再 spin/yield/
//    sleep 轮询。Close() 唤醒所有等待者。
//
// 5. 背压
//    数据条目数超过高水位触发 IsBackpressured，回落到低水位后解除；使用
//    滞后（hysteresis）避免阈值附近抖动。
//
// 6. 关闭语义
//    Close() 后拒绝新数据和控制消息，但允许消费者把剩余条目取完；
//    等待中的 Dequeue 在队列空或关闭时返回 nullopt。
//
// 线程安全：所有公共方法可由任意线程调用。on_data_available 回调在入队
// 线程上执行，必须快速返回且不得递归操作同一通道。
// ============================================================================

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>
#include <variant>

#include "core/common/data_batch.h"

namespace illuminator {

// ============================================================================
// Overloaded — std::visit 的辅助工具（C++17 标准技巧）
// ============================================================================
// 用法：
//   std::visit(Overloaded{
//       [](const DataBatchPtr& batch) { /* 处理数据 */ },
//       [](FlushSentinel)            { /* 处理刷盘信号 */ },
//   }, item);
template <class... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

// ============================================================================
// FlushSentinel — 刷盘信号（空载荷标记）
// ============================================================================
// 空结构体，仅作为“刷新”信号存在。由定时器或上层通过 InjectFlush()
// 注入，消费者收到后触发 Aggregator::Flush() 等刷新动作。
struct FlushSentinel {};

// ============================================================================
// ChannelItem — 通道中传输的消息类型
// ============================================================================
using ChannelItem = std::variant<DataBatchPtr, FlushSentinel>;

// ============================================================================
// DropPolicy — 数据队列满时的丢弃策略
// ============================================================================
// kDropNewest: 拒绝新数据（保留已排队数据）
// kDropOldest: 丢弃最旧的数据条目（保留最新数据）
// 控制消息不受该策略影响。
enum class DropPolicy : uint8_t {
    kDropNewest,
    kDropOldest,
};

// ============================================================================
// AsyncChannel — 异步有界通道
// ============================================================================
class AsyncChannel {
   public:
    // ---- 统计信息 ----
    struct Stats {
        std::atomic<uint64_t> enqueued{0};        // 成功入队的数据批次数
        std::atomic<uint64_t> dropped{0};         // 被丢弃的数据批次数
        std::atomic<uint64_t> dequeued{0};        // 成功出队的消息数（含控制）
        std::atomic<uint64_t> flush_injected{0};  // FlushSentinel 注入次数
        std::atomic<uint64_t> backpressure_events{0};  // 进入反压的次数
        std::atomic<uint64_t> bytes_enqueued{0};       // 累计入队数据字节
        std::atomic<uint64_t> bytes_dequeued{0};       // 累计出队数据字节
        std::atomic<uint64_t> control_dropped{0};      // 控制消息积压溢出次数
        std::atomic<uint64_t> wait_count{0};  // 调用 Dequeue 时队列为空的次数
    };

    // 控制消息独立积压上限。Flush 信号通常低频；设置有限上限避免异常
    // 生产者无限注入控制消息。达到上限后新的注入被拒绝并计数。
    static constexpr size_t kMaxControlBacklog = 256;

    // ---- 构造 ----
    // capacity:  数据条目容量（至少为 1）
    // policy:    数据队列满时的丢弃策略
    // high_wm:   高水位比例（触发反压）
    // low_wm:    低水位比例（解除反压）
    // max_bytes: 数据字节预算；0 表示不限
    explicit AsyncChannel(size_t capacity = 4096,
                          DropPolicy policy = DropPolicy::kDropNewest,
                          double high_wm = 0.8, double low_wm = 0.2,
                          size_t max_bytes = 0)
        : capacity_(capacity == 0 ? 1 : capacity),
          max_bytes_(max_bytes),
          drop_policy_(policy),
          high_wm_(high_wm),
          low_wm_(low_wm) {}

    ~AsyncChannel() { Close(); }

    AsyncChannel(const AsyncChannel&) = delete;
    AsyncChannel& operator=(const AsyncChannel&) = delete;

    // ====================================================================
    // TryEnqueue — 数据入队（生产端，非阻塞）
    // ====================================================================
    // bytes == 0 时使用 batch->RetainedBytes() 作为预算成本。
    // 返回 true 表示数据已进入通道；false 表示被拒绝/丢弃/通道已关闭。
    bool TryEnqueue(DataBatchPtr batch, size_t bytes = 0) {
        if (!batch)
            return false;

        const size_t cost = bytes != 0 ? bytes : batch->RetainedBytes();
        std::function<void()> notify;
        bool accepted = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_) {
                stats_.dropped.fetch_add(1, std::memory_order_relaxed);
                UpdateBackpressureLocked();
                return false;
            }

            // 单个批次超过整个预算：无论怎么腾空都无法容纳，直接拒绝，
            // 避免先丢弃所有旧数据再失败。
            if (max_bytes_ != 0 && cost > max_bytes_) {
                stats_.dropped.fetch_add(1, std::memory_order_relaxed);
                UpdateBackpressureLocked();
                return false;
            }

            if (!HasRoomLocked(cost)) {
                if (drop_policy_ == DropPolicy::kDropOldest) {
                    EvictOldestDataLocked(cost);
                }
                if (!HasRoomLocked(cost)) {
                    stats_.dropped.fetch_add(1, std::memory_order_relaxed);
                    UpdateBackpressureLocked();
                    return false;
                }
            }

            items_.push_back(Item{ChannelItem(std::move(batch)), cost, true});
            ++data_items_;
            data_bytes_ += cost;
            stats_.enqueued.fetch_add(1, std::memory_order_relaxed);
            stats_.bytes_enqueued.fetch_add(cost, std::memory_order_relaxed);
            UpdateBackpressureLocked();
            notify = on_data_available_;
            accepted = true;
            cv_.notify_one();
        }
        if (notify)
            notify();
        return accepted;
    }

    // ====================================================================
    // InjectFlush — 注入控制消息（不占数据额度）
    // ====================================================================
    // 控制消息使用独立积压预算：数据队列已满时仍然成功，不会驱逐数据。
    // 返回 false 仅当通道已关闭或控制积压达到 kMaxControlBacklog。
    bool InjectFlush() {
        std::function<void()> notify;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_)
                return false;
            if (control_items_ >= kMaxControlBacklog) {
                stats_.control_dropped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            items_.push_back(Item{ChannelItem(FlushSentinel{}), 0, false});
            ++control_items_;
            stats_.flush_injected.fetch_add(1, std::memory_order_relaxed);
            notify = on_data_available_;
            cv_.notify_one();
        }
        if (notify)
            notify();
        return true;
    }

    // ====================================================================
    // Dequeue — 阻塞出队
    // ====================================================================
    // 在 condition_variable 上等待，直到有消息、超时或通道关闭。
    // 返回 nullopt 表示超时/已关闭且无剩余消息。
    std::optional<ChannelItem> Dequeue(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (items_.empty() && !closed_) {
            stats_.wait_count.fetch_add(1, std::memory_order_relaxed);
            cv_.wait_for(lock, timeout,
                         [this] { return !items_.empty() || closed_; });
        }
        if (items_.empty())
            return std::nullopt;
        return PopFrontLocked();
    }

    // 非阻塞出队：立即返回，不等待。
    std::optional<ChannelItem> TryDequeue() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (items_.empty())
            return std::nullopt;
        return PopFrontLocked();
    }

    // 注册“有数据可用”回调。入队成功后在入队线程执行。
    // 回调只应做轻量通知（例如通知业务事件就绪），不得阻塞。
    void SetOnDataAvailable(std::function<void()> cb) {
        std::lock_guard<std::mutex> lock(mutex_);
        on_data_available_ = std::move(cb);
    }

    // 关闭通道：拒绝新的数据/控制消息，唤醒所有等待者。
    // 已排队的消息仍可被消费者取完。
    void Close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closed_)
                return;
            closed_ = true;
            cv_.notify_all();
        }
    }

    bool IsClosed() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closed_;
    }

    // ---- 状态查询 ----
    bool IsBackpressured() const {
        return backpressured_.load(std::memory_order_acquire);
    }

    size_t SizeApprox() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.size();
    }

    size_t SizeBytesApprox() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return data_bytes_;
    }

    size_t capacity() const { return capacity_; }
    size_t max_bytes() const { return max_bytes_; }

    const Stats& stats() const { return stats_; }

   private:
    // 通道中的统一条目。数据和控制在同一个 FIFO 中，保证 FlushSentinel
    // 与它之前入队的数据之间的顺序关系；容量/字节预算只统计数据条目。
    struct Item {
        ChannelItem value;
        size_t bytes = 0;
        bool is_data = false;
    };

    bool HasRoomLocked(size_t cost) const {
        if (data_items_ >= capacity_)
            return false;
        if (max_bytes_ != 0 && data_bytes_ + cost > max_bytes_)
            return false;
        return true;
    }

    // 丢弃最旧的数据条目，直到能容纳新数据或没有数据可丢。
    void EvictOldestDataLocked(size_t incoming_cost) {
        while (!HasRoomLocked(incoming_cost)) {
            auto it =
                std::find_if(items_.begin(), items_.end(),
                             [](const Item& item) { return item.is_data; });
            if (it == items_.end())
                break;  // 只有控制消息，不能为数据腾空间
            data_bytes_ -= it->bytes;
            --data_items_;
            items_.erase(it);
            stats_.dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }

    ChannelItem PopFrontLocked() {
        Item item = std::move(items_.front());
        items_.pop_front();
        if (item.is_data) {
            --data_items_;
            data_bytes_ -= item.bytes;
            stats_.bytes_dequeued.fetch_add(item.bytes,
                                            std::memory_order_relaxed);
        } else {
            --control_items_;
        }
        stats_.dequeued.fetch_add(1, std::memory_order_relaxed);
        UpdateBackpressureLocked();
        return std::move(item.value);
    }

    // 基于数据条目数的滞后水位判断；调用方必须持有 mutex_。
    void UpdateBackpressureLocked() {
        const double ratio =
            static_cast<double>(data_items_) / static_cast<double>(capacity_);
        bool was = backpressured_.load(std::memory_order_relaxed);
        if (!was && ratio >= high_wm_) {
            if (backpressured_.compare_exchange_strong(
                    was, true, std::memory_order_release)) {
                stats_.backpressure_events.fetch_add(1,
                                                     std::memory_order_relaxed);
            }
        } else if (was && ratio <= low_wm_) {
            backpressured_.store(false, std::memory_order_release);
        }
    }

    // ---- 底层数据结构 ----
    mutable std::mutex mutex_;    // 保护 items_、预算与回调
    std::condition_variable cv_;  // 数据/关闭通知
    std::deque<Item> items_;      // 数据 + 控制消息的 FIFO
    size_t capacity_;             // 数据条目容量
    size_t max_bytes_;            // 数据字节预算（0 = 不限）
    size_t data_items_ = 0;       // 当前数据条目数
    size_t data_bytes_ = 0;       // 当前数据字节数
    size_t control_items_ = 0;    // 当前控制消息数
    DropPolicy drop_policy_;
    double high_wm_;
    double low_wm_;
    bool closed_ = false;
    std::function<void()> on_data_available_;

    Stats stats_;
    std::atomic<bool> backpressured_{false};
};

}  // namespace illuminator
