// ============================================================================
// MetricSourceBase — /proc 指标采集组件的公共基类
// ============================================================================
//
// 五个采集组件在生命周期和配置处理上完全一致：
//   Init        解析配置并建立初始状态；
//   Reconfigure 重新解析配置，成功后清理基线（避免新旧口径混算）；
//   Pause/Resume 与 PauseCollection/ResumeCollection 同步暂停标志；
//   CheckSupport 在非 Linux 平台明确返回 kUnavailable。
//
// 子类只需实现 ParseConfig()（解析自己的键）和 Collect()（读取+差分），
// 以及可选的 ResetBaseline()（丢弃上一次快照）。
//
// 时间源由构造函数注入：生产环境使用 steady_clock，测试使用 ManualClock，
// 从而让速率类计算（磁盘/网络/进程 CPU）完全确定。
// ============================================================================

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "core/common/config.h"
#include "core/common/data_batch.h"
#include "core/common/proc_fs.h"
#include "core/common/status.h"
#include "core/common/config.h"
#include "collectors/common/metric_util.h"

namespace illuminator {

class MetricSourceBase {
   public:
    virtual ~MetricSourceBase() = default;
    virtual const char* Name() const = 0;
    virtual const char* Version() const = 0;
    // /proc 采集器没有独占内核句柄，保留统一资源释放接缝。
    Status Stop() { return Status::Ok(); }
    using NowFn = std::function<std::chrono::steady_clock::time_point()>;

    explicit MetricSourceBase(std::shared_ptr<ProcFs> proc_fs = nullptr,
                              NowFn now = nullptr,
                              uint32_t default_interval_ms = 1000)
        : proc_fs_(proc_fs ? std::move(proc_fs) : CreateRealProcFs()),
          now_(now ? std::move(now)
                   : NowFn([] { return std::chrono::steady_clock::now(); })),
          default_interval_ms_(default_interval_ms) {}

    virtual StatusOr<DataBatchPtr> Collect() = 0;

    // Init 只接受首次配置；配置非法时插件不进入可用状态。
    Status Init(const ConfigValue& config) {
        Status status = ParseConfig(config, /*initial=*/true);
        if (!status.ok())
            return status;
        ResetBaseline();
        return Status::Ok();
    }

    // 热更新：解析成功后才提交新配置；失败保持旧配置继续运行。
    Status Reconfigure(const ConfigValue& config) {
        Status status = ParseConfig(config, /*initial=*/false);
        if (!status.ok())
            return status;
        ResetBaseline();
        return Status::Ok();
    }

    uint32_t IntervalMs() const { return interval_ms_; }

    Status Start() { return Resume(); }

    Status Pause() {
        paused_ = true;
        return Status::Ok();
    }
    Status Resume() {
        ResetBaseline();
        paused_ = false;
        return Status::Ok();
    }

    Status CheckSupport() const {
#if defined(__linux__)
        return Status::Ok();
#else
        return Status::Error(StatusCode::kUnavailable,
                             std::string(Name()) + " requires Linux /proc");
#endif
    }

    bool IsPaused() const { return paused_; }

   protected:
    // 解析插件专属配置。initial=false 表示 Reconfigure；实现必须先完整
    // 校验再写成员，避免解析到一半失败留下混合配置。
    virtual Status ParseConfig(const ConfigValue& config, bool initial) = 0;

    // 丢弃增量基线。首次 Init、Reconfigure、Resume 后都可能调用。
    virtual void ResetBaseline() {}

    std::chrono::steady_clock::time_point Now() const { return now_(); }
    uint32_t DefaultIntervalMs() const { return default_interval_ms_; }

    std::shared_ptr<ProcFs> proc_fs_;
    NowFn now_;
    uint32_t interval_ms_ = 1000;
    bool paused_ = false;

   private:
    uint32_t default_interval_ms_;
};

}  // namespace illuminator
