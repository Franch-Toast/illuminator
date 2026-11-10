// ============================================================================
// ProcessCpuSource — 进程级 CPU / 内存采集
// ============================================================================
//
// 数据来源：/proc/<pid>/stat。utime/stime 是累计 jiffies，首轮建立基线，
// 之后按“ΔCPU jiffies / (Δ墙钟秒 × USER_HZ)”计算百分比；100% 表示占满
// 一个逻辑核（与 top 的定义一致，多线程进程可超过 100%）。
//
// 稳定身份：进程退出后 PID 会被复用，因此基线键是 "pid:starttime"。
// starttime 来自 stat 第 22 列（系统启动后的 jiffies），同一个 PID 的新
// 进程会得到不同的键，自然重新建立基线而不是产生错误的大速率。
//
// 过滤：
//   target_pids        只采集这些 PID（空 = 不按 PID 过滤）
//   target_comms       只采集 comm 完全匹配的进程（空 = 不按名字过滤）
//                      两者同时配置时取并集。
//   top_n              按 CPU% 降序只保留前 N 条（0 = 全部）
//   threshold_percent  低于该 CPU% 的进程不输出（默认 0，即全部输出）
//   include_threads    线程级采集；当前未实现，配置为 true 会明确报错
//
// 输出（labels: pid, comm, start_time）：
//   cpu_percent, user_percent, system_percent, rss_bytes, vsize_bytes,
//   threads, state
//
// 首次采集只建立基线；新出现/退出的进程不会输出虚假的 0% 记录。
// ============================================================================

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <unistd.h>

#include "core/common/proc_fs.h"
#include "collectors/common/metric_source_base.h"

namespace illuminator {

class ProcessCpuSource : public MetricSourceBase {
   public:
    explicit ProcessCpuSource(std::shared_ptr<ProcFs> proc_fs = nullptr,
                              NowFn now = nullptr, long clock_ticks = 0,
                              uint64_t page_size = 0)
        : MetricSourceBase(std::move(proc_fs), std::move(now)),
          clock_ticks_(clock_ticks > 0 ? clock_ticks : DetectClockTicks()),
          page_size_(page_size > 0 ? page_size : DetectPageSize()) {}

    const char* Name() const override { return "process_cpu"; }
    const char* Version() const override { return "1.0.0"; }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = NewMetricBatch(interval_ms_, Name());
        if (paused_)
            return batch;

        std::vector<proc::ProcessStat> processes;
        for (const auto& name : proc_fs_->ListDir("/proc")) {
            char* end = nullptr;
            const long pid = std::strtol(name.c_str(), &end, 10);
            if (end == name.c_str() || *end != '\0' || pid <= 0)
                continue;
            proc::ProcessStat stat;
            const std::string text =
                proc_fs_->ReadFile("/proc/" + name + "/stat");
            if (text.empty() || !ParseProcStatText(text, stat))
                continue;
            if (!MatchesFilter(stat))
                continue;
            processes.push_back(std::move(stat));
        }

        const auto now = Now();
        if (!has_baseline_) {
            RebuildBaseline(processes);
            last_time_ = now;
            has_baseline_ = true;
            return batch;
        }

        const double elapsed = ElapsedSeconds(last_time_, now);
        if (elapsed <= 0.0)
            return batch;  // 时间未推进，无法计算速率

        const double tick_budget = elapsed * static_cast<double>(clock_ticks_);

        struct Snapshot {
            proc::ProcessStat stat;
            double cpu_percent = 0.0;
            double user_percent = 0.0;
            double system_percent = 0.0;
        };
        std::vector<Snapshot> samples;
        std::unordered_map<std::string, Baseline> next_baseline;
        next_baseline.reserve(processes.size());

        for (const auto& stat : processes) {
            const std::string id = IdentityOf(stat);
            next_baseline[id] =
                Baseline{stat.utime, stat.stime, stat.starttime};

            auto it = baseline_.find(id);
            if (it == baseline_.end())
                continue;  // 新进程：下一轮再计算

            const Baseline& prev = it->second;
            // 同一 starttime 的计数器只应单调递增；回退说明数据异常。
            if (stat.utime < prev.utime || stat.stime < prev.stime)
                continue;

            Snapshot snapshot;
            snapshot.stat = stat;
            const double user_ticks =
                static_cast<double>(stat.utime - prev.utime);
            const double system_ticks =
                static_cast<double>(stat.stime - prev.stime);
            const double total_ticks = user_ticks + system_ticks;
            if (tick_budget > 0.0) {
                snapshot.user_percent = 100.0 * user_ticks / tick_budget;
                snapshot.system_percent = 100.0 * system_ticks / tick_budget;
                snapshot.cpu_percent = 100.0 * total_ticks / tick_budget;
            }
            if (snapshot.cpu_percent < threshold_percent_)
                continue;
            samples.push_back(std::move(snapshot));
        }

        std::sort(samples.begin(), samples.end(),
                  [](const Snapshot& a, const Snapshot& b) {
                      return a.cpu_percent > b.cpu_percent;
                  });
        if (top_n_ > 0 && samples.size() > top_n_) {
            samples.resize(top_n_);
        }

        for (const auto& sample : samples) {
            const auto& stat = sample.stat;
            MetricLabels labels{
                {"pid", std::to_string(stat.pid)},
                {"comm", stat.comm},
                {"start_time", std::to_string(stat.starttime)},
            };
            Record& record = AddMetricRecord(*batch, labels);
            PutMetricField(*batch, record, "cpu_percent", sample.cpu_percent);
            PutMetricField(*batch, record, "user_percent", sample.user_percent);
            PutMetricField(*batch, record, "system_percent",
                           sample.system_percent);
            const uint64_t rss_pages =
                stat.rss_pages > 0 ? static_cast<uint64_t>(stat.rss_pages) : 0;
            PutMetricField(*batch, record, "rss_bytes", rss_pages * page_size_);
            PutMetricField(*batch, record, "vsize_bytes", stat.vsize);
            PutMetricField(*batch, record, "threads",
                           static_cast<uint64_t>(stat.num_threads));
            PutMetricField(*batch, record, "state", std::string(1, stat.state));
        }

        baseline_ = std::move(next_baseline);
        last_time_ = now;
        return batch;
    }

   protected:
    Status ParseConfig(const ConfigValue& config, bool /*initial*/) override {
        Status status = ValidateConfigKeys(
            config,
            {"interval_ms", "target_pids", "target_comms", "top_n",
             "threshold_percent", "include_threads"},
            Name());
        if (!status.ok())
            return status;

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, DefaultIntervalMs(), &interval);
        if (!status.ok())
            return status;

        if (config["include_threads"].AsBool(false)) {
            return Status::Error(
                StatusCode::kUnimplemented,
                "process_cpu: include_threads is not implemented yet");
        }

        const int64_t top_n = config["top_n"].AsInt(0);
        if (top_n < 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "process_cpu: top_n must be >= 0");
        }
        const double threshold = config["threshold_percent"].AsDouble(0.0);
        if (threshold < 0.0 || threshold > 100.0) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "process_cpu: threshold_percent must be within [0, 100]");
        }

        std::unordered_set<uint32_t> pids;
        for (const auto& text : config["target_pids"].AsList()) {
            char* end = nullptr;
            const long pid = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || pid <= 0) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "process_cpu: invalid target_pids entry '" + text + "'");
            }
            pids.insert(static_cast<uint32_t>(pid));
        }
        std::unordered_set<std::string> comms;
        for (const auto& comm : config["target_comms"].AsList()) {
            if (!comm.empty())
                comms.insert(comm);
        }

        interval_ms_ = interval;
        target_pids_ = std::move(pids);
        target_comms_ = std::move(comms);
        top_n_ = static_cast<size_t>(top_n);
        threshold_percent_ = threshold;
        return Status::Ok();
    }

    void ResetBaseline() override {
        baseline_.clear();
        has_baseline_ = false;
    }

   private:
    struct Baseline {
        uint64_t utime = 0;
        uint64_t stime = 0;
        uint64_t starttime = 0;
    };

    static long DetectClockTicks() {
        const long value = sysconf(_SC_CLK_TCK);
        return value > 0 ? value : 100;
    }

    static uint64_t DetectPageSize() {
        const long value = sysconf(_SC_PAGESIZE);
        return value > 0 ? static_cast<uint64_t>(value) : 4096;
    }

    static std::string IdentityOf(const proc::ProcessStat& stat) {
        return std::to_string(stat.pid) + ":" + std::to_string(stat.starttime);
    }

    bool MatchesFilter(const proc::ProcessStat& stat) const {
        if (target_pids_.empty() && target_comms_.empty())
            return true;
        if (target_pids_.count(stat.pid) != 0)
            return true;
        if (target_comms_.count(stat.comm) != 0)
            return true;
        return false;
    }

    void RebuildBaseline(const std::vector<proc::ProcessStat>& processes) {
        baseline_.clear();
        baseline_.reserve(processes.size());
        for (const auto& stat : processes) {
            Baseline baseline;
            baseline.utime = stat.utime;
            baseline.stime = stat.stime;
            baseline.starttime = stat.starttime;
            baseline_[IdentityOf(stat)] = baseline;
        }
    }

    long clock_ticks_;
    uint64_t page_size_;

    std::unordered_set<uint32_t> target_pids_;
    std::unordered_set<std::string> target_comms_;
    size_t top_n_ = 0;
    double threshold_percent_ = 0.0;

    std::unordered_map<std::string, Baseline> baseline_;
    std::chrono::steady_clock::time_point last_time_{};
    bool has_baseline_ = false;
};

}  // namespace illuminator
