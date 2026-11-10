// ============================================================================
// SystemNetworkSource — 网络接口流量采集
// ============================================================================
//
// 数据来源：/proc/net/dev。每个接口一行，接收/发送各 8 个累计计数。
// 与磁盘插件相同，首轮建立基线，之后用差值和单调时间计算速率，同时保留
// 累计值供下游做总量统计。
//
// 过滤：
//   interfaces       只采集列出的接口（空 = 全部）
//   exclude          排除的接口
//   include_loopback 是否包含 lo（默认 false；若显式列在 interfaces 中则
//                    仍然采集）
//
// 输出（labels: interface=<name>）：
//   rx_bytes, tx_bytes, rx_packets, tx_packets, rx_errors, tx_errors,
//   rx_dropped, tx_dropped, rx_fifo, tx_fifo, rx_frame, collisions, carrier,
//   rx_bytes_per_sec, tx_bytes_per_sec, rx_packets_per_sec,
//   tx_packets_per_sec
//
// 首轮只建立基线；接口计数回退时本轮速率按 0（接口重建/驱动重载）。
// ============================================================================

#pragma once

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

class SystemNetworkSource : public MetricSourceBase {
   public:
    explicit SystemNetworkSource(std::shared_ptr<ProcFs> proc_fs = nullptr,
                                 NowFn now = nullptr)
        : MetricSourceBase(std::move(proc_fs), std::move(now)) {}

    const char* Name() const override { return "system_network"; }
    const char* Version() const override { return "1.0.0"; }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = NewMetricBatch(interval_ms_, Name());
        if (paused_)
            return batch;

        const std::string text = proc_fs_->ReadFile("/proc/net/dev");
        if (text.empty()) {
            return Status::Error(StatusCode::kUnavailable,
                                 "cannot read /proc/net/dev");
        }
        std::vector<NetDevEntry> current = ParseNetDevText(text);

        std::unordered_map<std::string, NetDevEntry> selected;
        selected.reserve(current.size());
        for (auto& entry : current) {
            if (!AcceptInterface(entry.interface))
                continue;
            selected[entry.interface] = std::move(entry);
        }

        const auto now = Now();
        if (!has_baseline_) {
            previous_ = std::move(selected);
            previous_time_ = now;
            has_baseline_ = true;
            return batch;
        }

        const double elapsed = ElapsedSeconds(previous_time_, now);

        for (const auto& [name, cur] : selected) {
            Record& record =
                AddMetricRecord(*batch, MetricLabels{{"interface", name}});

            PutMetricField(*batch, record, "rx_bytes", cur.rx_bytes);
            PutMetricField(*batch, record, "tx_bytes", cur.tx_bytes);
            PutMetricField(*batch, record, "rx_packets", cur.rx_packets);
            PutMetricField(*batch, record, "tx_packets", cur.tx_packets);
            PutMetricField(*batch, record, "rx_errors", cur.rx_errs);
            PutMetricField(*batch, record, "tx_errors", cur.tx_errs);
            PutMetricField(*batch, record, "rx_dropped", cur.rx_drop);
            PutMetricField(*batch, record, "tx_dropped", cur.tx_drop);
            PutMetricField(*batch, record, "rx_fifo", cur.rx_fifo);
            PutMetricField(*batch, record, "tx_fifo", cur.tx_fifo);
            PutMetricField(*batch, record, "rx_frame", cur.rx_frame);
            PutMetricField(*batch, record, "collisions", cur.tx_colls);
            PutMetricField(*batch, record, "carrier", cur.tx_carrier);

            auto it = previous_.find(name);
            if (it == previous_.end() || elapsed <= 0.0)
                continue;
            const NetDevEntry& prev = it->second;
            const bool valid = cur.rx_bytes >= prev.rx_bytes &&
                               cur.tx_bytes >= prev.tx_bytes &&
                               cur.rx_packets >= prev.rx_packets &&
                               cur.tx_packets >= prev.tx_packets;
            if (!valid)
                continue;

            const double d_rx =
                static_cast<double>(cur.rx_bytes - prev.rx_bytes);
            const double d_tx =
                static_cast<double>(cur.tx_bytes - prev.tx_bytes);
            const double d_rx_pkts =
                static_cast<double>(cur.rx_packets - prev.rx_packets);
            const double d_tx_pkts =
                static_cast<double>(cur.tx_packets - prev.tx_packets);
            PutMetricField(*batch, record, "rx_bytes_per_sec", d_rx / elapsed);
            PutMetricField(*batch, record, "tx_bytes_per_sec", d_tx / elapsed);
            PutMetricField(*batch, record, "rx_packets_per_sec",
                           d_rx_pkts / elapsed);
            PutMetricField(*batch, record, "tx_packets_per_sec",
                           d_tx_pkts / elapsed);
        }

        previous_ = std::move(selected);
        previous_time_ = now;
        return batch;
    }

   protected:
    Status ParseConfig(const ConfigValue& config, bool /*initial*/) override {
        Status status = ValidateConfigKeys(
            config,
            {"interval_ms", "interfaces", "exclude", "include_loopback"},
            Name());
        if (!status.ok())
            return status;

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, DefaultIntervalMs(), &interval);
        if (!status.ok())
            return status;

        interval_ms_ = interval;
        interfaces_.clear();
        for (const auto& name : config["interfaces"].AsList()) {
            interfaces_.insert(name);
        }
        exclude_.clear();
        for (const auto& name : config["exclude"].AsList()) {
            exclude_.insert(name);
        }
        include_loopback_ = config["include_loopback"].AsBool(false);
        return Status::Ok();
    }

    void ResetBaseline() override {
        previous_.clear();
        has_baseline_ = false;
    }

   private:
    bool AcceptInterface(const std::string& name) const {
        if (!interfaces_.empty() && interfaces_.count(name) == 0)
            return false;
        if (exclude_.count(name) != 0)
            return false;
        if (name == "lo" && !include_loopback_ &&
            interfaces_.count(name) == 0) {
            return false;
        }
        return true;
    }

    std::unordered_set<std::string> interfaces_;
    std::unordered_set<std::string> exclude_;
    bool include_loopback_ = false;

    std::unordered_map<std::string, NetDevEntry> previous_;
    std::chrono::steady_clock::time_point previous_time_{};
    bool has_baseline_ = false;
};

}  // namespace illuminator
