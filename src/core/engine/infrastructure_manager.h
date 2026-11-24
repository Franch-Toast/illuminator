// 共享运行设施：只创建一个事件循环和两个数据池，不理解业务类型。
// PipelineManager 必须先停止全部 Pipeline，再 Stop 本设施；这样 worker 中
// 的业务调用和输出资源不会因池/事件循环提前析构而失效。
#pragma once
#include <memory>
#include <mutex>
#include "core/common/config.h"
#include "core/engine/event_loop.h"
#include "core/threading/thread_pool.h"
namespace illuminator {
class InfrastructureManager {
   public:
    static InfrastructureManager& Instance() {
        static InfrastructureManager i;
        return i;
    }
    // 生命周期锁串行化 Start/Stop；状态锁仅保护设施句柄与配置。
    Status Start(const EngineConfig& config = {}) {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        std::lock_guard<std::mutex> lock(mutex_);
        if (started_)
            return Status::Error(StatusCode::kAlreadyExists,
                                 "infrastructure already started");
        auto valid = ValidateEngineConfig(config);
        if (!valid.ok())
            return valid;
        config_ = config;
        loop_ = CreatePlatformEventLoop();
        if (!loop_)
            return Status::Error(StatusCode::kUnavailable,
                                 "event loop unavailable");
        auto status = loop_->Start();
        if (!status.ok())
            return status;
        process_ = std::make_shared<ThreadPool>(Options(
            config.process_pool_threads, "process",
            config.process_max_queue_items, config.process_max_in_flight));
        sink_ = std::make_shared<ThreadPool>(
            Options(config.sink_pool_threads, "sink",
                    config.sink_max_queue_items, config.sink_max_in_flight));
        started_ = true;
        return Status::Ok();
    }
    // 停机先停止事件通知，再排空共享池；调用方必须已排空所有 Pipeline。
    Status Stop() {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        std::shared_ptr<ThreadPool> process, sink;
        EventLoop* loop;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!started_)
                return Status::Ok();
            started_ = false;
            process = process_;
            sink = sink_;
            loop = loop_.get();
        }
        auto status = loop->Stop();
        if (!status.ok())
            return status;
        process->DrainAndStop();
        sink->DrainAndStop();
        // 已停止的 EventLoop 对象保留到下次 Start，确保旧 Pipeline 清理
        // 已撤销句柄时仍能访问有效对象。
        {
            std::lock_guard<std::mutex> lock(mutex_);
            process_.reset();
            sink_.reset();
        }
        return Status::Ok();
    }
    bool IsStarted() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return started_;
    }
    EngineConfig GetEngineConfig() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return config_;
    }
    EngineConfig::ChannelConfig GetChannelConfig() const {
        return GetEngineConfig().channel;
    }
    // 借用指针：只在本轮设施生命周期内有效，不能跨下一次 Start 保存。
    EventLoop* GetEventLoop() {
        std::lock_guard<std::mutex> lock(mutex_);
        return loop_.get();
    }
    std::shared_ptr<ThreadPool> GetProcessPool() {
        std::lock_guard<std::mutex> lock(mutex_);
        return process_;
    }
    std::shared_ptr<ThreadPool> GetSinkPool() {
        std::lock_guard<std::mutex> lock(mutex_);
        return sink_;
    }

   private:
    static ThreadPool::Options Options(size_t threads, const char* name,
                                       size_t queued, size_t in_flight) {
        ThreadPool::Options o;
        o.threads = threads ? threads : 2;
        o.name_prefix = name;
        o.max_queue_items = queued;
        o.max_in_flight = in_flight;
        return o;
    }
    InfrastructureManager() = default;
    ~InfrastructureManager() { Stop(); }
    mutable std::mutex mutex_;
    std::mutex lifecycle_mutex_;
    bool started_ = false;
    EngineConfig config_;
    std::unique_ptr<EventLoop> loop_;
    std::shared_ptr<ThreadPool> process_, sink_;
};
}  // namespace illuminator
