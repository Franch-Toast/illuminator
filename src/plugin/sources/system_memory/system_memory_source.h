// ============================================================================
// SystemMemorySource — 系统内存采集
// ============================================================================
//
// 数据来源：/proc/meminfo。所有字段单位是 kB，输出统一换算为字节。
//
// 与 CPU/磁盘不同，meminfo 是瞬时值而不是累计计数器，因此首轮即可输出，
// 不需要基线。used_bytes 采用内核对“可用内存”的定义：
//
//   used = MemTotal - MemAvailable
//
// 若内核不提供 MemAvailable（< 3.14），退化为
//   used = MemTotal - MemFree - Buffers - Cached
//
// 配置：
//   interval_ms     采集间隔（默认 1000）
//   include_swap    是否输出 swap_total/swap_free（默认 true）
//   include_cached  是否输出 buffers/cached（默认 true）
//
// 输出（labels: memory=system）：
//   total_bytes, free_bytes, available_bytes, used_bytes, used_percent,
//   buffers_bytes, cached_bytes, swap_total_bytes, swap_free_bytes,
//   dirty_bytes, writeback_bytes, slab_bytes
//
// 本期只读 /proc/meminfo，不做 cgroup v1/v2 采集。
// ============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/common/proc_fs.h"
#include "plugin/sources/common/metric_source_base.h"

namespace illuminator {

class SystemMemorySource : public MetricSourceBase {
public:
    explicit SystemMemorySource(std::shared_ptr<ProcFs> proc_fs = nullptr,
                                NowFn now = nullptr)
        : MetricSourceBase(std::move(proc_fs), std::move(now)) {}

    const char* Name() const override { return "system_memory"; }
    const char* Version() const override { return "1.0.0"; }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = NewMetricBatch(interval_ms_, Name());
        if (paused_) return batch;

        const std::string text = proc_fs_->ReadFile("/proc/meminfo");
        if (text.empty()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "cannot read /proc/meminfo");
        }
        MemInfoSnapshot mem = ParseMemInfoText(text);
        const uint64_t total_kb = mem.Get("MemTotal");
        if (total_kb == 0) {
            return Status::Error(StatusCode::kUnavailable,
                                 "/proc/meminfo lacks MemTotal");
        }

        const uint64_t free_kb = mem.Get("MemFree");
        const uint64_t available_kb = mem.Get("MemAvailable");
        const uint64_t buffers_kb = mem.Get("Buffers");
        const uint64_t cached_kb = mem.Get("Cached");

        uint64_t used_kb = 0;
        if (available_kb > 0) {
            used_kb = total_kb > available_kb ? total_kb - available_kb : 0;
        } else {
            const uint64_t reclaimable = free_kb + buffers_kb + cached_kb;
            used_kb = total_kb > reclaimable ? total_kb - reclaimable : 0;
        }

        constexpr uint64_t kKiB = 1024;
        Record& record =
            AddMetricRecord(*batch, MetricLabels{{"memory", "system"}});
        PutMetricField(*batch, record, "total_bytes", total_kb * kKiB);
        PutMetricField(*batch, record, "free_bytes", free_kb * kKiB);
        PutMetricField(*batch, record, "available_bytes",
                       available_kb * kKiB);
        PutMetricField(*batch, record, "used_bytes", used_kb * kKiB);
        PutMetricField(*batch, record, "used_percent",
                       Percent(used_kb, total_kb));
        if (include_cached_) {
            PutMetricField(*batch, record, "buffers_bytes", buffers_kb * kKiB);
            PutMetricField(*batch, record, "cached_bytes", cached_kb * kKiB);
        }
        if (include_swap_) {
            PutMetricField(*batch, record, "swap_total_bytes",
                           mem.Get("SwapTotal") * kKiB);
            PutMetricField(*batch, record, "swap_free_bytes",
                           mem.Get("SwapFree") * kKiB);
        }
        PutMetricField(*batch, record, "dirty_bytes",
                       mem.Get("Dirty") * kKiB);
        PutMetricField(*batch, record, "writeback_bytes",
                       mem.Get("Writeback") * kKiB);
        PutMetricField(*batch, record, "slab_bytes", mem.Get("Slab") * kKiB);
        return batch;
    }

protected:
    Status ParseConfig(const ConfigValue& config, bool /*initial*/) override {
        Status status = ValidateConfigKeys(
            config, {"interval_ms", "include_swap", "include_cached"}, Name());
        if (!status.ok()) return status;

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, DefaultIntervalMs(), &interval);
        if (!status.ok()) return status;

        interval_ms_ = interval;
        include_swap_ = config["include_swap"].AsBool(true);
        include_cached_ = config["include_cached"].AsBool(true);
        return Status::Ok();
    }

private:
    bool include_swap_ = true;
    bool include_cached_ = true;
};

}  // namespace illuminator
