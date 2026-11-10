// ============================================================================
// SystemDiskSource — 块设备 I/O 采集
// ============================================================================
//
// 数据来源：/proc/diskstats。字段为自启动以来的累计计数；本插件保存上一
// 次快照，用“差值 / 经过时间”计算速率，同时保留累计值便于下游聚合。
//
// 扇区大小按 512 字节换算（Linux 的 diskstats 固定以 512B 扇区计）。
//
// 过滤：
//   devices            只采集列出的设备（空 = 全部）
//   exclude            排除的设备
//   include_partitions 是否包含分区（默认 false）。分区通过“去掉末尾数字
//                      后是当前设备列表中的块设备”判定，可正确处理
//                      nvme0n1（整盘）与 nvme0n1p1（分区）。
//
// 输出（labels: device=<name>）：
//   reads, writes, sectors_read, sectors_written, read_bytes, write_bytes,
//   read_bytes_per_sec, write_bytes_per_sec, iops, io_util_percent,
//   in_flight
//
// 首轮只建立基线并返回空批次；设备计数回退（重启/热插拔）时本轮速率按 0。
// ============================================================================

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/common/proc_fs.h"
#include "collectors/common/metric_source_base.h"

namespace illuminator {

class SystemDiskSource : public MetricSourceBase {
   public:
    explicit SystemDiskSource(std::shared_ptr<ProcFs> proc_fs = nullptr,
                              NowFn now = nullptr)
        : MetricSourceBase(std::move(proc_fs), std::move(now)) {}

    const char* Name() const override { return "system_disk"; }
    const char* Version() const override { return "1.0.0"; }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = NewMetricBatch(interval_ms_, Name());
        if (paused_)
            return batch;

        const std::string text = proc_fs_->ReadFile("/proc/diskstats");
        if (text.empty()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "cannot read /proc/diskstats");
        }
        std::vector<DiskStatEntry> current = ParseDiskStatsText(text);

        // 当前所有块设备名用于判断分区（去掉末尾数字后是否存在同名整盘）。
        std::unordered_set<std::string> all_names;
        all_names.reserve(current.size());
        for (const auto& entry : current)
            all_names.insert(entry.device);

        std::unordered_map<std::string, DiskStatEntry> selected;
        selected.reserve(current.size());
        for (auto& entry : current) {
            if (!AcceptDevice(entry.device, all_names))
                continue;
            selected[entry.device] = std::move(entry);
        }

        const auto now = Now();
        if (!has_baseline_) {
            previous_ = std::move(selected);
            previous_time_ = now;
            has_baseline_ = true;
            return batch;
        }

        const double elapsed = ElapsedSeconds(previous_time_, now);

        for (const auto& [device, cur] : selected) {
            MetricLabels labels{{"device", device}};
            Record& record = AddMetricRecord(*batch, labels);

            PutMetricField(*batch, record, "reads", cur.reads_completed);
            PutMetricField(*batch, record, "writes", cur.writes_completed);
            PutMetricField(*batch, record, "sectors_read", cur.sectors_read);
            PutMetricField(*batch, record, "sectors_written",
                           cur.sectors_written);
            PutMetricField(*batch, record, "read_bytes",
                           cur.sectors_read * uint64_t{512});
            PutMetricField(*batch, record, "write_bytes",
                           cur.sectors_written * uint64_t{512});
            PutMetricField(*batch, record, "in_flight", cur.in_flight);

            auto it = previous_.find(device);
            if (it == previous_.end() || elapsed <= 0.0) {
                // 新设备或时间未推进：本轮只输出累计值，不编造速率。
                continue;
            }
            const DiskStatEntry& prev = it->second;
            const bool valid = cur.reads_completed >= prev.reads_completed &&
                               cur.writes_completed >= prev.writes_completed &&
                               cur.sectors_read >= prev.sectors_read &&
                               cur.sectors_written >= prev.sectors_written &&
                               cur.io_ms >= prev.io_ms;
            if (!valid)
                continue;

            const uint64_t d_reads = cur.reads_completed - prev.reads_completed;
            const uint64_t d_writes =
                cur.writes_completed - prev.writes_completed;
            const uint64_t d_sectors_read =
                cur.sectors_read - prev.sectors_read;
            const uint64_t d_sectors_written =
                cur.sectors_written - prev.sectors_written;
            const uint64_t d_io_ms = cur.io_ms - prev.io_ms;

            PutMetricField(
                *batch, record, "read_bytes_per_sec",
                static_cast<double>(d_sectors_read * 512ULL) / elapsed);
            PutMetricField(
                *batch, record, "write_bytes_per_sec",
                static_cast<double>(d_sectors_written * 512ULL) / elapsed);
            PutMetricField(*batch, record, "iops",
                           static_cast<double>(d_reads + d_writes) / elapsed);
            const double busy_ms = static_cast<double>(d_io_ms);
            const double window_ms = elapsed * 1000.0;
            PutMetricField(*batch, record, "io_util_percent",
                           window_ms > 0.0
                               ? std::min(100.0, busy_ms * 100.0 / window_ms)
                               : 0.0);
        }

        // 以本轮快照作为下一轮基线；设备消失后不会留下陈旧条目。
        previous_ = std::move(selected);
        previous_time_ = now;
        return batch;
    }

   protected:
    Status ParseConfig(const ConfigValue& config, bool /*initial*/) override {
        Status status = ValidateConfigKeys(
            config, {"interval_ms", "devices", "exclude", "include_partitions"},
            Name());
        if (!status.ok())
            return status;

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, DefaultIntervalMs(), &interval);
        if (!status.ok())
            return status;

        interval_ms_ = interval;
        devices_.clear();
        for (const auto& device : config["devices"].AsList()) {
            devices_.insert(device);
        }
        exclude_.clear();
        for (const auto& device : config["exclude"].AsList()) {
            exclude_.insert(device);
        }
        include_partitions_ = config["include_partitions"].AsBool(false);
        return Status::Ok();
    }

    void ResetBaseline() override {
        previous_.clear();
        has_baseline_ = false;
    }

   private:
    bool AcceptDevice(const std::string& name,
                      const std::unordered_set<std::string>& all_names) const {
        if (!devices_.empty() && devices_.count(name) == 0)
            return false;
        if (exclude_.count(name) != 0)
            return false;
        if (!include_partitions_ && IsPartition(name, all_names))
            return false;
        return true;
    }

    // 分区判定：去掉末尾数字后的前缀是当前发现的整盘名。
    // sda1 -> sda（存在）；nvme0n1 -> nvme0n（不存在）；mmcblk0p1 -> mmcblk0p。
    static bool IsPartition(const std::string& name,
                            const std::unordered_set<std::string>& all_names) {
        if (name.empty())
            return false;
        size_t pos = name.size();
        while (pos > 0 && name[pos - 1] >= '0' && name[pos - 1] <= '9')
            --pos;
        if (pos == name.size())
            return false;  // 不以数字结尾，不是分区
        const std::string base = name.substr(0, pos);
        if (base.empty())
            return false;
        if (all_names.count(base) != 0)
            return true;
        // mmcblk0p1 / nvme0n1p1 这类命名在整盘和分区号之间多一个 'p'。
        if (base.back() == 'p' &&
            all_names.count(base.substr(0, base.size() - 1))) {
            return true;
        }
        return false;
    }

    std::unordered_set<std::string> devices_;
    std::unordered_set<std::string> exclude_;
    bool include_partitions_ = false;

    std::unordered_map<std::string, DiskStatEntry> previous_;
    std::chrono::steady_clock::time_point previous_time_{};
    bool has_baseline_ = false;
};

}  // namespace illuminator
