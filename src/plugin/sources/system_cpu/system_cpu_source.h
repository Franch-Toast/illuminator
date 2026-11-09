// ============================================================================
// SystemCpuSource — 系统 CPU 利用率采集
// ============================================================================
//
// 数据来源：/proc/stat 的 "cpu" 汇总行与 "cpuN" 核心行。
//
// /proc/stat 给出的是自启动以来的累计 jiffies，不能直接当利用率使用。
// 采集器保存上一次快照，用两次快照的差值计算区间百分比：
//
//   total = user+nice+system+idle+iowait+irq+softirq+steal
//   busy  = total - idle - iowait
//   user% = 100 * Δ(user+nice) / Δtotal
//
// 首轮只建立基线并返回空批次，避免输出没有统计意义的 0%。若某个核心在
// 两次采集之间下线（热插拔），差值出现回退，该核心本轮跳过。
//
// 配置：
//   interval_ms        采集间隔（50..60000，默认 1000）
//   per_cpu            是否输出每个核心（默认 true；false 时只输出总计行）
//   include_load       是否附带 load1/5/15（默认 true，写在总计行上）
//   include_frequency  是否附带每核心当前频率 MHz（默认 false，读 sysfs）
//
// 输出：
//   labels: cpu=cpu | cpu0 | cpu1 ...
//   fields: user_pct, system_pct, idle_pct, iowait_pct, irq_pct,
//           softirq_pct, steal_pct, busy_pct, total_jiffies_delta
//           总计行另有 load1/load5/load15；核心行可选 frequency_mhz
// ============================================================================

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/common/proc_fs.h"
#include "plugin/sources/common/metric_source_base.h"

namespace illuminator {

class SystemCpuSource : public MetricSourceBase {
public:
    explicit SystemCpuSource(std::shared_ptr<ProcFs> proc_fs = nullptr,
                             NowFn now = nullptr)
        : MetricSourceBase(std::move(proc_fs), std::move(now)) {}

    const char* Name() const override { return "system_cpu"; }
    const char* Version() const override { return "1.0.0"; }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = NewMetricBatch(interval_ms_, Name());
        if (paused_) return batch;

        const std::string stat_text = proc_fs_->ReadFile("/proc/stat");
        if (stat_text.empty()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "cannot read /proc/stat");
        }
        proc::CpuSnapshot current = ParseCpuSnapshotText(stat_text);
        if (current.cores.empty()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "/proc/stat has no cpu lines");
        }

        if (!has_baseline_) {
            previous_ = std::move(current);
            has_baseline_ = true;
            return batch;
        }

        // 用上一次快照建立名字索引；本轮只对名字仍存在的核心计算。
        std::unordered_map<std::string, const proc::CoreJiffies*> prev_by_name;
        prev_by_name.reserve(previous_.cores.size());
        for (const auto& core : previous_.cores) {
            prev_by_name[core.name] = &core;
        }

        const proc::CoreJiffies* total_now = nullptr;
        for (const auto& core : current.cores) {
            if (core.name == "cpu") {
                total_now = &core;
                continue;
            }
        }

        // 先输出总计行，便于下游按单条记录查看整机利用率。
        if (total_now != nullptr) {
            auto it = prev_by_name.find(total_now->name);
            if (it != prev_by_name.end()) {
                Record& record = AppendCpuRecord(*batch, *it->second,
                                                 *total_now,
                                                 /*is_total=*/true);
                if (include_load_) {
                    proc::LoadAvg load =
                        ParseLoadAvgText(proc_fs_->ReadFile("/proc/loadavg"));
                    PutMetricField(*batch, record, "load1", load.load1);
                    PutMetricField(*batch, record, "load5", load.load5);
                    PutMetricField(*batch, record, "load15", load.load15);
                }
            }
        }

        for (const auto& core : current.cores) {
            if (core.name == "cpu") continue;
            if (!per_cpu_) break;
            auto it = prev_by_name.find(core.name);
            if (it == prev_by_name.end()) continue;  // 新上线核心，下一轮再算
            Record& record = AppendCpuRecord(*batch, *it->second, core,
                                             /*is_total=*/false);
            if (include_frequency_) {
                AppendFrequency(*batch, record, core.name);
            }
        }

        // 当前快照成为下一轮基线。
        previous_ = std::move(current);
        return batch;
    }

protected:
    Status ParseConfig(const ConfigValue& config, bool /*initial*/) override {
        Status status = ValidateConfigKeys(
            config,
            {"interval_ms", "per_cpu", "include_load", "include_frequency"},
            Name());
        if (!status.ok()) return status;

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, DefaultIntervalMs(), &interval);
        if (!status.ok()) return status;

        interval_ms_ = interval;
        per_cpu_ = config["per_cpu"].AsBool(true);
        include_load_ = config["include_load"].AsBool(true);
        include_frequency_ = config["include_frequency"].AsBool(false);
        return Status::Ok();
    }

    void ResetBaseline() override { has_baseline_ = false; }

private:
    // 计算并追加一条 CPU 记录；差值非法（计数器回退/无变化）返回 false。
    Record& AppendCpuRecord(DataBatch& batch,
                            const proc::CoreJiffies& prev,
                            const proc::CoreJiffies& cur, bool is_total) {
        MetricLabels labels{{"cpu", cur.name}};
        if (is_total) labels.push_back({"scope", "total"});
        Record& record = AddMetricRecord(batch, labels);

        // 快照之间计数器只应单调递增；任何字段回退说明发生了重启/热插拔，
        // 本轮按 0 处理并依靠下一轮重建基线。
        const bool valid = cur.user >= prev.user && cur.nice >= prev.nice &&
                           cur.system >= prev.system && cur.idle >= prev.idle &&
                           cur.iowait >= prev.iowait && cur.irq >= prev.irq &&
                           cur.softirq >= prev.softirq &&
                           cur.steal >= prev.steal;
        if (!valid) {
            PutMetricField(batch, record, "total_jiffies_delta", uint64_t{0});
            return record;
        }

        const uint64_t d_user = (cur.user - prev.user) + (cur.nice - prev.nice);
        const uint64_t d_system = cur.system - prev.system;
        const uint64_t d_idle = cur.idle - prev.idle;
        const uint64_t d_iowait = cur.iowait - prev.iowait;
        const uint64_t d_irq = cur.irq - prev.irq;
        const uint64_t d_softirq = cur.softirq - prev.softirq;
        const uint64_t d_steal = cur.steal - prev.steal;
        const uint64_t total = d_user + d_system + d_idle + d_iowait + d_irq +
                               d_softirq + d_steal;
        const uint64_t busy = total - d_idle - d_iowait;

        PutMetricField(batch, record, "user_pct", Percent(d_user, total));
        PutMetricField(batch, record, "system_pct",
                       Percent(d_system, total));
        PutMetricField(batch, record, "idle_pct", Percent(d_idle, total));
        PutMetricField(batch, record, "iowait_pct",
                       Percent(d_iowait, total));
        PutMetricField(batch, record, "irq_pct", Percent(d_irq, total));
        PutMetricField(batch, record, "softirq_pct",
                       Percent(d_softirq, total));
        PutMetricField(batch, record, "steal_pct", Percent(d_steal, total));
        PutMetricField(batch, record, "busy_pct", Percent(busy, total));
        PutMetricField(batch, record, "total_jiffies_delta", total);
        return record;
    }

    // /sys/devices/system/cpu/cpuN/cpufreq/scaling_cur_freq 单位为 kHz。
    void AppendFrequency(DataBatch& batch, Record& record,
                         const std::string& core_name) {
        if (core_name.size() <= 3) return;
        const std::string index = core_name.substr(3);
        if (index.find_first_not_of("0123456789") != std::string::npos) return;

        const std::string path = "/sys/devices/system/cpu/cpu" + index +
                                 "/cpufreq/scaling_cur_freq";
        const std::string text = proc_fs_->ReadFile(path);
        if (text.empty()) return;
        char* end = nullptr;
        const double khz = std::strtod(text.c_str(), &end);
        if (end == text.c_str() || khz <= 0) return;
        PutMetricField(batch, record, "frequency_mhz", khz / 1000.0);
    }

    proc::CpuSnapshot previous_;
    bool has_baseline_ = false;
    bool per_cpu_ = true;
    bool include_load_ = true;
    bool include_frequency_ = false;
};

}  // namespace illuminator
