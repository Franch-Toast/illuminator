// ============================================================================
// InfrastructureManager — 基础设施管理器
// ============================================================================
//
// 最底层组件，只管理共享基础设施（事件循环、三组线程池），不管理 Pipeline。
//
// 职责：
//   1. 管理 TimerWheel（EventLoop 的定时器门面，唯一事件线程）
//   2. 管理 CollectPool（采集线程池，Source）
//   3. 管理 ProcessPool（短数据处理，Processor/Aggregator）
//   4. 管理 SinkPool（写入线程池，Sink）
//   5. 基础设施的启动、停止与线程预算
//
// 不负责：
//   ✗ 构建 Pipeline
//   ✗ 注册插件业务定时器
//   ✗ 管理插件实例
//
// 并发约束：
//   - Start/Stop 由宿主线程调用，内部加锁，可安全重复 Stop；
//   - Get* 方法在 Start 之后可并发调用；Stop 与 Get* 并发由调用方保证
//     不释放正在使用的池（Pipeline/PluginManager 先停业务再停基础设施）；
//   - 线程池回调中不得再次调用 Start/Stop。
//
// 线程预算：
//   CollectPool + ProcessPool + SinkPool + 1 个事件线程 + 管理线程，
//   不含 dedicated 插件线程；dedicated 线程由 PluginManager 计入同一预算。
// ============================================================================

#pragma once

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include "core/common/config.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "core/engine/event_loop.h"
#include "core/engine/timer_wheel.h"
#include "core/threading/thread_pool.h"

namespace illuminator {

class InfrastructureManager {
public:
    static InfrastructureManager& Instance() {
        static InfrastructureManager inst;
        return inst;
    }

    Status Start(const EngineConfig& config = EngineConfig{}) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (started_.load(std::memory_order_acquire)) {
            return Status::Error(StatusCode::kAlreadyExists,
                                 "InfrastructureManager already started");
        }

        {
            std::lock_guard<std::mutex> config_lock(config_mutex_);
            engine_config_ = config;
        }

        const size_t collect_threads =
            config.collect_pool_threads > 0 ? config.collect_pool_threads : 2;
        const size_t process_threads =
            config.process_pool_threads > 0 ? config.process_pool_threads : 2;
        size_t sink_threads = config.sink_pool_threads;
        if (sink_threads == 0) {
            sink_threads = std::max(2u, std::thread::hardware_concurrency() / 2);
        }

        collect_pool_ = std::make_shared<ThreadPool>(
            MakeOptions(collect_threads, "collector",
                        config.collect_max_queue_items,
                        config.collect_max_in_flight));
        process_pool_ = std::make_shared<ThreadPool>(
            MakeOptions(process_threads, "processor",
                        config.process_max_queue_items,
                        config.process_max_in_flight));
        sink_pool_ = std::make_shared<ThreadPool>(
            MakeOptions(sink_threads, "sink-write",
                        config.sink_max_queue_items,
                        config.sink_max_in_flight));

        // 事件线程统一由 TimerWheel 持有；eBPF ring buffer 等 fd 监听通过
        // GetEventLoop() 复用同一个线程，避免额外的隐藏线程。
        timer_.Start();

        IL_INFO("InfrastructureManager started: CollectPool={} threads, "
                "ProcessPool={} threads, SinkPool={} threads, event_loop={}",
                collect_threads, process_threads, sink_threads,
                config.event_loop_threads);
        started_.store(true, std::memory_order_release);
        return Status::Ok();
    }

    Status Stop() {
        // 只串行化 Start/Stop；停止过程中不持有 getter 使用的锁，避免
        // worker 回调查询配置/池时与关机 join 互相等待。
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!started_.exchange(false, std::memory_order_acq_rel)) {
            return Status::Ok();
        }

        // 先停事件源（定时器/监听），再停业务线程池。
        timer_.Stop();

        if (collect_pool_) {
            collect_pool_->DrainAndStop();
            collect_pool_.reset();
        }
        if (process_pool_) {
            process_pool_->DrainAndStop();
            process_pool_.reset();
        }
        if (sink_pool_) {
            sink_pool_->DrainAndStop();
            sink_pool_.reset();
        }

        IL_INFO("InfrastructureManager stopped");
        return Status::Ok();
    }

    bool IsStarted() const {
        return started_.load(std::memory_order_acquire);
    }

    EngineConfig GetEngineConfig() const {
        std::lock_guard<std::mutex> lock(config_mutex_);
        return engine_config_;
    }

    const EngineConfig::ChannelConfig& GetChannelConfig() const {
        return engine_config_.channel;
    }

    TimerWheel& GetTimerWheel() { return timer_; }

    // 统一事件循环（TimerWheel 底层）。Start 之后有效。
    EventLoop* GetEventLoop() { return timer_.GetEventLoop(); }

    std::shared_ptr<ThreadPool> GetCollectPool() { return collect_pool_; }
    std::shared_ptr<ThreadPool> GetProcessPool() { return process_pool_; }
    std::shared_ptr<ThreadPool> GetSinkPool() { return sink_pool_; }

private:
    InfrastructureManager() = default;
    ~InfrastructureManager() { Stop(); }

    InfrastructureManager(const InfrastructureManager&) = delete;
    InfrastructureManager& operator=(const InfrastructureManager&) = delete;

    static ThreadPool::Options MakeOptions(size_t threads,
                                           const std::string& name_prefix,
                                           size_t max_queue_items,
                                           size_t max_in_flight) {
        ThreadPool::Options options;
        options.threads = threads;
        options.name_prefix = name_prefix;
        options.max_queue_items = max_queue_items;
        options.max_in_flight = max_in_flight;
        return options;
    }

    std::mutex lifecycle_mutex_;         // 串行化 Start/Stop
    mutable std::mutex config_mutex_;    // 保护 engine_config_
    std::atomic<bool> started_{false};
    EngineConfig engine_config_;
    TimerWheel timer_;
    std::shared_ptr<ThreadPool> collect_pool_;
    std::shared_ptr<ThreadPool> process_pool_;
    std::shared_ptr<ThreadPool> sink_pool_;
};

}  // namespace illuminator
