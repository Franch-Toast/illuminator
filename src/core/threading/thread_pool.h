// ============================================================================
// Illuminator 线程池 — 带硬容量与关闭语义的通用任务执行器
// ============================================================================
//
// 标准生产者-消费者模式线程池，用于并行处理数据批次的各个阶段。
// 与“无界队列 + 永远接受”的简单线程池相比，本实现强调三点：
//
//   1. 准入（admission）：提交前在池锁内同时检查条目数、字节数、在途任务数，
//      检查与入队是同一个原子步骤，不会出现“先检查后入队”的竞态。
//   2. 显式结果：TrySubmit 返回 kAccepted / kFull / kClosing / kUnavailable，
//      调用方（Pipeline 调度器）可以据此进入 Waiting 而不是盲目排队。
//   3. 确定性关闭：Close 拒绝新任务但继续执行已接受的；DrainAndStop 等待
//      已接受任务完成；CancelPending 明确取消尚未开始的任务并通过完成回调
//      通知调用方（future 会以 broken_promise 结束）。
//
// 容量等待（TrySubmitOrWait）用于Pipeline：池满时登记一次性 waiter，容量释放
// 后在池锁外按 FIFO 顺序回调 on_wake；调用方在回调中重新尝试提交。登记与
// 容量检查在同一把锁内完成，避免“刚检查完就满/刚满就被释放”的丢唤醒。
//
// 兼容性：原有 Submit / DrainAndStop / PendingTasks / NumThreads 接口保留。
// Submit 在池拒绝时仍返回 future，get() 会抛异常（与“任务永远不会执行”
// 相比更明确）。
//
// 使用示例：
// ==========
//   ThreadPool pool(4);
//   auto future = pool.Submit([](int x) { return x * 2; }, 21);
//   int result = future.get();  // 阻塞等待，result = 42
//
// 所有公共方法线程安全；完成回调在 worker 线程执行，必须快速返回。
// ============================================================================

#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/threading/thread_util.h"

namespace illuminator {

class ThreadPool {
   public:
    // ---- 提交结果 ----
    enum class SubmitResult {
        kAccepted,     // 已接受并进入队列
        kFull,         // 条目/字节/在途额度已满，可稍后重试
        kClosing,      // 池正在关闭，不再接受新任务
        kUnavailable,  // 池未运行或状态异常
    };

    // 任务成本：用于硬容量记账。
    //   queue_items — 占用的逻辑条目数（通常为 1）
    //   bytes       — 该任务在排队/执行期间需要保留的字节额度
    struct TaskCost {
        TaskCost() = default;
        TaskCost(size_t items, size_t cost_bytes)
            : queue_items(items), bytes(cost_bytes) {}

        size_t queue_items = 1;
        size_t bytes = 0;
    };

    using WaiterId = uint64_t;  // 0 表示无效

    // 完成回调：true 表示任务正常执行结束（包括业务返回错误），
    // false 表示任务在开始前被 CancelPending 取消。
    using CompletionCallback = std::function<void(bool executed)>;

    // ---- 池配置 ----
    // 所有 *_max 为 0 表示不限制对应维度。生产环境建议设置有限值；
    // 默认值保持宽松以兼容旧调用点，新的 Pipeline 会显式配置。
    struct Options {
        size_t threads = 1;
        std::string name_prefix = "pool-worker";
        size_t max_queue_items = 0;
        size_t max_queue_bytes = 0;
        size_t max_in_flight = 0;
    };

    // ---- 运行时统计 ----
    struct Stats {
        size_t threads = 0;
        size_t queued_items = 0;     // 当前队列中的任务条目数
        size_t pending_items = 0;    // 已接受但未完成的任务条目数
        size_t reserved_bytes = 0;   // 已接受但未完成的字节额度
        size_t in_flight = 0;        // 正在执行的任务数
        size_t in_flight_bytes = 0;  // 正在执行任务占用的字节额度
        size_t waiters = 0;          // 当前容量等待者数量
        uint64_t accepted = 0;       // 累计接受任务数
        uint64_t rejected = 0;       // 累计拒绝任务数
        uint64_t cancelled = 0;      // 累计取消任务数
        bool closing = false;        // 是否已停止接受新任务
    };

    explicit ThreadPool(
        size_t num_threads = std::thread::hardware_concurrency(),
        const std::string& name_prefix = "pool-worker") {
        Options options;
        options.threads = num_threads;
        options.name_prefix = name_prefix;
        StartWorkers(options);
    }

    explicit ThreadPool(const Options& options) { StartWorkers(options); }

    // 析构：停止接受新任务，等待已接受任务完成，再 join 所有 worker。
    ~ThreadPool() { DrainAndStop(); }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // ========================================================================
    // 提交接口
    // ========================================================================

    // 提交一个无返回值的任务。task 为空时返回 kUnavailable。
    SubmitResult TrySubmit(std::function<void()> task) {
        return TrySubmit(std::move(task), TaskCost{}, CompletionCallback{});
    }

    SubmitResult TrySubmit(std::function<void()> task, TaskCost cost) {
        return TrySubmit(std::move(task), cost, CompletionCallback{});
    }

    // 带完成回调的提交。回调在任务完成（或取消）后执行一次。
    SubmitResult TrySubmit(std::function<void()> task, TaskCost cost,
                           CompletionCallback on_done) {
        if (!task)
            return SubmitResult::kUnavailable;

        std::vector<std::function<void()>> wakes;
        SubmitResult result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result = CheckAdmissionLocked(cost);
            if (result == SubmitResult::kAccepted) {
                AdmitLocked(std::move(task), std::move(on_done), cost);
            } else {
                ++rejected_;
                // 被拒绝时不需要唤醒容量等待者：池仍然是满的或已关闭。
            }
            // 从 Close() 中等待的调用者也需要被唤醒以观察到 kClosing。
            if (result == SubmitResult::kClosing) {
                wakes = TakeWaitersLocked();
            }
        }
        cv_.notify_one();
        RunCallbacks(wakes);
        return result;
    }

    // 提交或等待容量。
    //
    // 在池锁内完成“容量检查 + waiter 登记”，因此不会丢失唤醒：
    //   - 若当前可接受且 recheck()（可为空）返回 true，则直接入队；
    //   - 否则登记一次性 waiter，返回 kFull / kClosing。
    //
    // on_wake 在容量释放后于调用线程（worker/CancelPending/Close）之外执行，
    // 调用方应重新调用 TrySubmit；on_wake 必须快速返回，不能阻塞。
    // recheck 在池锁内执行，必须只做轻量判断且不得回调本池。
    SubmitResult TrySubmitOrWait(std::function<void()> task, TaskCost cost,
                                 std::function<bool()> recheck,
                                 std::function<void()> on_wake,
                                 WaiterId* out_waiter_id = nullptr) {
        if (!task)
            return SubmitResult::kUnavailable;

        SubmitResult result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result = CheckAdmissionLocked(cost);
            if (result == SubmitResult::kAccepted) {
                if (recheck && !recheck()) {
                    // 调用方自身的附加条件不满足：不占用额度，等待下次唤醒。
                    RegisterWaiterLocked(std::move(on_wake), out_waiter_id);
                    result = SubmitResult::kFull;
                } else {
                    AdmitLocked(std::move(task), CompletionCallback{}, cost);
                }
            } else if (result == SubmitResult::kFull) {
                RegisterWaiterLocked(std::move(on_wake), out_waiter_id);
            }
        }
        if (result == SubmitResult::kAccepted) {
            cv_.notify_one();
        }
        return result;
    }

    // 只登记容量等待，不提交任务。用于“重新入队由调用方稍后完成”的调度器。
    // 返回的 waiter 会在下一次容量释放时回调一次；调用方应在登记后重新检查
    // 容量并尝试提交，以消除“检查后、登记前恰好释放”的窗口。
    WaiterId WaitForCapacity(std::function<void()> on_wake) {
        if (!on_wake)
            return 0;
        std::lock_guard<std::mutex> lock(mutex_);
        WaiterId id = 0;
        RegisterWaiterLocked(std::move(on_wake), &id);
        return id;
    }

    // 撤销一个尚未触发的容量等待。已触发的 waiter 无法撤销。
    void CancelWaiter(WaiterId id) {
        if (id == 0)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = std::find_if(waiters_.begin(), waiters_.end(),
                               [id](const Waiter& w) { return w.id == id; });
        if (it != waiters_.end()) {
            waiters_.erase(it);
        }
    }

    // 兼容旧接口：返回 future。若池拒绝提交，future.get() 抛出异常。
    template <typename F, typename... Args>
    auto Submit(F&& f, Args&&... args)
        -> std::future<std::invoke_result_t<F, Args...>> {
        using ReturnType = std::invoke_result_t<F, Args...>;

        auto promise = std::make_shared<std::promise<ReturnType>>();
        auto future = promise->get_future();

        // 绑定参数后放入 shared_ptr，保证任务对象在队列中存活。
        auto bound = std::make_shared<std::function<ReturnType()>>(
            std::bind(std::forward<F>(f), std::forward<Args>(args)...));

        auto result = TrySubmit(
            [promise, bound]() { InvokeAndSet<ReturnType>(*bound, promise); });

        if (result != SubmitResult::kAccepted) {
            promise->set_exception(std::make_exception_ptr(
                std::runtime_error("ThreadPool::Submit rejected: " +
                                   std::string(ResultName(result)))));
        }
        return future;
    }

    // ========================================================================
    // 关闭与取消
    // ========================================================================

    // 停止接受新任务；已在队列中的任务继续执行。
    // 等待容量的 waiter 会被唤醒一次，使调用方观察到 kClosing。
    void Close() {
        std::vector<std::function<void()>> wakes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (closing_)
                return;
            closing_ = true;
            wakes = TakeWaitersLocked();
        }
        RunCallbacks(wakes);  // waiter 重新提交时会得到 kClosing
    }

    // 停止接受新任务，执行完已接受任务后停止所有 worker。
    // 可重复调用；重复调用只等待 join 完成。
    void DrainAndStop() {
        Close();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable())
                w.join();
        }
    }

    // 取消所有尚未开始执行的任务（已开始的任务会继续完成）。
    // 被取消任务的完成回调以 executed=false 调用。
    void CancelPending() {
        std::deque<Task> cancelled;
        std::vector<std::function<void()>> wakes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!tasks_.empty()) {
                Task& task = tasks_.front();
                pending_items_ -= task.cost.queue_items;
                pending_bytes_ -= task.cost.bytes;
                cancelled.push_back(std::move(task));
                tasks_.pop_front();
                ++cancelled_;
            }
            wakes = TakeWaitersLocked();
        }
        cv_.notify_all();
        for (auto& task : cancelled) {
            if (task.on_done)
                task.on_done(false);
        }
        RunCallbacks(wakes);
    }

    // ========================================================================
    // 查询
    // ========================================================================

    // 兼容旧接口：当前排队任务条目数。
    size_t PendingTasks() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return tasks_.size();
    }

    // 工作线程总数（运行期不变）。
    size_t NumThreads() const noexcept { return workers_.size(); }

    bool IsClosing() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return closing_;
    }

    Stats GetStats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        Stats stats;
        stats.threads = workers_.size();
        stats.queued_items = tasks_.size();
        stats.pending_items = pending_items_;
        stats.reserved_bytes = pending_bytes_;
        stats.in_flight = in_flight_;
        stats.in_flight_bytes = in_flight_bytes_;
        stats.waiters = waiters_.size();
        stats.accepted = accepted_;
        stats.rejected = rejected_;
        stats.cancelled = cancelled_;
        stats.closing = closing_;
        return stats;
    }

    static const char* ResultName(SubmitResult result) {
        switch (result) {
            case SubmitResult::kAccepted:
                return "accepted";
            case SubmitResult::kFull:
                return "full";
            case SubmitResult::kClosing:
                return "closing";
            case SubmitResult::kUnavailable:
                return "unavailable";
        }
        return "unknown";
    }

   private:
    struct Task {
        std::function<void()> fn;
        CompletionCallback on_done;
        TaskCost cost;
    };

    struct Waiter {
        WaiterId id = 0;
        std::function<void()> on_wake;
    };

    // ---- 初始化 worker ----
    void StartWorkers(Options options) {
        if (options.threads == 0)
            options.threads = 1;
        max_queue_items_ = options.max_queue_items;
        max_queue_bytes_ = options.max_queue_bytes;
        max_in_flight_ = options.max_in_flight;

        for (size_t i = 0; i < options.threads; ++i) {
            workers_.emplace_back([this, prefix = options.name_prefix, i]() {
                SetThreadName(prefix + "-" + std::to_string(i));
                WorkerLoop();
            });
        }
    }

    // 必须在持有 mutex_ 时调用。检查顺序：关闭 → 空任务 → 条目/字节/在途。
    SubmitResult CheckAdmissionLocked(const TaskCost& cost) const {
        if (closing_)
            return SubmitResult::kClosing;
        // 条目上限只约束“排队中”的任务；正在执行的任务由 max_in_flight
        // 单独约束。否则单线程池在有一个任务执行时，队列永远空不出一格。
        if (max_queue_items_ != 0 &&
            tasks_.size() + cost.queue_items > max_queue_items_) {
            return SubmitResult::kFull;
        }
        if (max_queue_bytes_ != 0 &&
            pending_bytes_ + cost.bytes > max_queue_bytes_) {
            return SubmitResult::kFull;
        }
        if (max_in_flight_ != 0 && in_flight_ >= max_in_flight_) {
            return SubmitResult::kFull;
        }
        return SubmitResult::kAccepted;
    }

    // 必须在持有 mutex_ 时调用，且已确认准入通过。
    void AdmitLocked(std::function<void()> task, CompletionCallback on_done,
                     const TaskCost& cost) {
        pending_items_ += cost.queue_items;
        pending_bytes_ += cost.bytes;
        ++accepted_;
        tasks_.push_back(Task{std::move(task), std::move(on_done), cost});
    }

    void RegisterWaiterLocked(std::function<void()> on_wake,
                              WaiterId* out_waiter_id) {
        Waiter waiter;
        waiter.id = next_waiter_id_++;
        if (next_waiter_id_ == 0)
            next_waiter_id_ = 1;  // 回绕保护
        waiter.on_wake = std::move(on_wake);
        waiters_.push_back(std::move(waiter));
        if (out_waiter_id)
            *out_waiter_id = waiters_.back().id;
    }

    // 取出所有 waiter（FIFO 顺序）。容量释放时全部给一次重试机会，
    // 避免某个 waiter 因字节条件不满足而阻塞后面本可成功的等待者。
    std::vector<std::function<void()>> TakeWaitersLocked() {
        std::vector<std::function<void()>> callbacks;
        callbacks.reserve(waiters_.size());
        for (auto& waiter : waiters_) {
            if (waiter.on_wake)
                callbacks.push_back(std::move(waiter.on_wake));
        }
        waiters_.clear();
        return callbacks;
    }

    static void RunCallbacks(std::vector<std::function<void()>>& callbacks) {
        for (auto& cb : callbacks) {
            if (!cb)
                continue;
            try {
                cb();
            } catch (...) {
                // waiter 回调异常不能影响线程池；吞掉并继续。
            }
        }
    }

    // ---- 工作线程主循环 ----
    // 每个 worker 在条件变量上等待任务。Close 后继续消费队列；
    // DrainAndStop 设置 stop_ 后，队列为空时 worker 退出。
    void WorkerLoop() {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });

                if (stop_ && tasks_.empty())
                    return;

                task = std::move(tasks_.front());
                tasks_.pop_front();
                ++in_flight_;
                in_flight_bytes_ += task.cost.bytes;
            }

            bool executed = true;
            try {
                task.fn();
            } catch (...) {
                // 业务异常不能杀死 worker。完成回调仍然执行，
                // 调度器据此复位插件执行权。
            }

            std::vector<std::function<void()>> wakes;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --in_flight_;
                in_flight_bytes_ -= task.cost.bytes;
                pending_bytes_ -= task.cost.bytes;
                pending_items_ -= task.cost.queue_items;
                wakes = TakeWaitersLocked();
            }
            if (task.on_done) {
                try {
                    task.on_done(executed);
                } catch (...) {
                }
            }
            RunCallbacks(wakes);
            // 容量已释放，唤醒一个空闲 worker 处理队列中的任务。
            cv_.notify_one();
        }
    }

    // ---- 模板辅助：把返回值/异常写入 promise ----
    template <typename R, typename Fn>
    static void InvokeAndSet(Fn&& fn,
                             const std::shared_ptr<std::promise<R>>& p) {
        try {
            if constexpr (std::is_void<R>::value) {
                fn();
                p->set_value();
            } else {
                p->set_value(fn());
            }
        } catch (...) {
            p->set_exception(std::current_exception());
        }
    }

    std::vector<std::thread> workers_;  // 工作线程
    std::deque<Task> tasks_;            // FIFO 任务队列
    mutable std::mutex mutex_;          // 保护队列、额度、waiter 与状态
    std::condition_variable cv_;        // 任务通知 + 停止通知
    std::vector<Waiter> waiters_;       // 容量等待者（一次性，FIFO）

    size_t max_queue_items_ = 0;  // 0 = 不限
    size_t max_queue_bytes_ = 0;  // 0 = 不限
    size_t max_in_flight_ = 0;    // 0 = 不限

    size_t pending_items_ = 0;    // 已接受未完成条目
    size_t pending_bytes_ = 0;    // 已接受未完成字节
    size_t in_flight_ = 0;        // 正在执行任务数
    size_t in_flight_bytes_ = 0;  // 正在执行任务字节

    uint64_t accepted_ = 0;
    uint64_t rejected_ = 0;
    uint64_t cancelled_ = 0;
    WaiterId next_waiter_id_ = 1;

    bool closing_ = false;  // 停止接受新任务
    bool stop_ = false;     // worker 在队列空时退出
};

}  // namespace illuminator
