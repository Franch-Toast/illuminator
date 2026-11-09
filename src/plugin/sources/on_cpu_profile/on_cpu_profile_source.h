// ============================================================================
// OnCpuProfileSource — 指定进程的 on-CPU 火焰图数据源（eBPF）
// ============================================================================
//
// 与 /proc 指标插件的区别：
//   - 采样由内核 perf_event 驱动，用户态只做周期性“累计计数差分”；
//   - 输出 DataBatch::kProfile + StackSample，而不是 Record；
//   - 默认构建不链接 libbpf：后端返回 kUnavailable，明确告知需要
//     --config=ebpf 与 CAP_BPF/CAP_PERFMON（绝不静默输出空数据）。
//
// 配置：
//   sample_hz          1..999（默认 49）
//   target_pids        PID 列表（与 target_names 至少配置一个）
//   target_names       comm 列表（最长 15 字符）
//   stack_depth        1..127（默认 127）
//   user_stacks        默认 true
//   kernel_stacks      默认 true
//   stack_map_entries  栈地址表条目上限（默认 16384）
//   count_map_entries  聚合表条目上限（默认 16384）
//   mode               仅支持 aggregated
//   interval_ms        用户态读取 map 的周期（默认 1000）
//
// 首次 Collect 只建立基线；之后每个窗口输出 count=增量 的 StackSample。
// 栈帧顺序：后端返回 leaf→root，Source 反转为 DataBatch 约定的 root→leaf，
// 这样 StackSymbolizer 与 FoldedStackSink 无需再关心后端顺序。
// ============================================================================

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/common/data_batch.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "ebpf_common/include/event_types.h"
#include "plugin/api/source_plugin.h"
#include "plugin/sources/common/metric_util.h"
#include "plugin/sources/on_cpu_profile/on_cpu_profile_backend.h"

namespace illuminator {

class OnCpuProfileSource : public SourcePlugin {
public:
    // backend 为空时使用默认工厂：普通构建为不可用后端，ebpf 构建为真实后端。
    explicit OnCpuProfileSource(
        std::shared_ptr<OnCpuProfileBackend> backend = nullptr)
        : backend_(backend ? std::move(backend)
                           : CreateDefaultOnCpuProfileBackend()) {}

    const char* Name() const override { return "on_cpu_profile"; }
    const char* Version() const override { return "1.0.0"; }
    uint32_t IntervalMs() const override { return interval_ms_; }

    Status Init(const ConfigValue& config) override {
        Status status = ParseConfig(config);
        if (!status.ok()) return status;
        configured_ = true;
        return Status::Ok();
    }

    Status CheckSupport() const override {
        return backend_->CheckSupport();
    }

    Status Start() override {
        if (!configured_) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "on_cpu_profile: Init() not called");
        }
        Status status = backend_->Start(config_);
        if (!status.ok()) return status;
        status = backend_->Resume();
        if (!status.ok()) backend_->Stop();
        return status;
    }

    Status Stop() override {
        Status status = backend_->Stop();
        has_baseline_ = false;
        last_counts_.clear();
        return status;
    }

    Status Pause() override { return PauseCollection(); }
    Status Resume() override { return ResumeCollection(); }

    Status PauseCollection() override {
        paused_ = true;
        return backend_->Pause();
    }

    Status ResumeCollection() override {
        // 恢复时丢弃旧基线，避免把暂停期间累计的采样错误归入第一个窗口。
        has_baseline_ = false;
        last_counts_.clear();
        Status status = backend_->Resume();
        if (status.ok()) paused_ = false;
        return status;
    }

    StatusOr<DataBatchPtr> Collect() override {
        auto batch = std::make_shared<DataBatch>(DataBatch::Type::kProfile);
        batch->SetMeta("plugin", Name());
        if (!configured_) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "on_cpu_profile: Init() not called");
        }
        if (paused_) return batch;

        std::vector<OnCpuStackCount> snapshot;
        Status status = backend_->Snapshot(&snapshot);
        if (!status.ok()) return status;

        std::unordered_map<std::string, uint64_t> current;
        current.reserve(snapshot.size());
        std::vector<std::pair<const OnCpuStackCount*, uint64_t>> deltas;
        for (const auto& record : snapshot) {
            const std::string key = KeyOf(record);
            current[key] = record.count;
            if (!has_baseline_) continue;
            auto it = last_counts_.find(key);
            const uint64_t previous = it == last_counts_.end() ? 0 : it->second;
            if (record.count > previous) {
                deltas.emplace_back(&record, record.count - previous);
            }
        }

        if (!has_baseline_) {
            has_baseline_ = true;
            last_counts_ = std::move(current);
            return batch;
        }

        for (const auto& [record, delta] : deltas) {
            StackSample& sample = batch->AddStackSample();
            sample.pid = record->pid;
            sample.tid = record->tid;
            sample.comm = batch->InternString(record->comm);
            sample.count = delta;
            sample.sample_type = SampleType::kOnCpu;
            sample.kernel_stack_id = record->kernel_stack_id;
            sample.user_stack_id = record->user_stack_id;
            AppendFrames(record->kernel_addresses, &sample.kernel_stack);
            AppendFrames(record->user_addresses, &sample.user_stack);
        }

        last_counts_ = std::move(current);
        return batch;
    }

    Status Reconfigure(const ConfigValue& /*config*/) override {
        return Status::Error(
            StatusCode::kRequiresRestart,
            "on_cpu_profile: sampling settings are applied at Start; "
            "restart the pipeline after Stop/Start");
    }

protected:
    // 测试接缝：观察后端配置，或替换为 fake backend。
    std::shared_ptr<OnCpuProfileBackend> backend() const { return backend_; }

private:
    Status ParseConfig(const ConfigValue& config) {
        Status status = ValidateConfigKeys(
            config,
            {"sample_hz", "target_pids", "target_names", "stack_depth",
             "user_stacks", "kernel_stacks", "stack_map_entries",
             "count_map_entries", "mode", "interval_ms"},
            Name());
        if (!status.ok()) return status;

        OnCpuProfileConfig parsed;
        const int64_t sample_hz = config["sample_hz"].AsInt(49);
        if (sample_hz < 1 || sample_hz > 999) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "on_cpu_profile: sample_hz must be 1..999");
        }
        parsed.sample_hz = static_cast<uint32_t>(sample_hz);

        for (const auto& text : config["target_pids"].AsList()) {
            char* end = nullptr;
            const long pid = std::strtol(text.c_str(), &end, 10);
            if (end == text.c_str() || *end != '\0' || pid <= 0) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "on_cpu_profile: invalid target_pids entry '" + text +
                        "'");
            }
            parsed.target_pids.push_back(static_cast<uint32_t>(pid));
        }
        for (const auto& name : config["target_names"].AsList()) {
            if (name.empty() || name.size() >= TASK_COMM_LEN) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "on_cpu_profile: target_names entry must be 1..15 chars");
            }
            parsed.target_names.push_back(name);
        }
        if (parsed.target_pids.empty() && parsed.target_names.empty()) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "on_cpu_profile: target_pids or target_names is required");
        }

        const int64_t depth = config["stack_depth"].AsInt(MAX_STACK_DEPTH);
        if (depth < 1 || depth > MAX_STACK_DEPTH) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "on_cpu_profile: stack_depth must be 1.." +
                                     std::to_string(MAX_STACK_DEPTH));
        }
        parsed.stack_depth = static_cast<uint32_t>(depth);
        parsed.user_stacks = config["user_stacks"].AsBool(true);
        parsed.kernel_stacks = config["kernel_stacks"].AsBool(true);
        if (!parsed.user_stacks && !parsed.kernel_stacks) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "on_cpu_profile: at least one of user_stacks/kernel_stacks "
                "must be true");
        }
        parsed.stack_map_entries = static_cast<uint32_t>(
            std::max<int64_t>(1, config["stack_map_entries"].AsInt(16384)));
        parsed.count_map_entries = static_cast<uint32_t>(
            std::max<int64_t>(1, config["count_map_entries"].AsInt(16384)));

        const std::string mode = config["mode"].AsString("aggregated");
        if (mode != "aggregated") {
            return Status::Error(StatusCode::kUnimplemented,
                                 "on_cpu_profile: only mode=aggregated is "
                                 "supported");
        }

        uint32_t interval = interval_ms_;
        status = ParseIntervalMs(config, 1000, &interval);
        if (!status.ok()) return status;

        config_ = std::move(parsed);
        interval_ms_ = interval;
        return Status::Ok();
    }

    static std::string KeyOf(const OnCpuStackCount& record) {
        return std::to_string(record.pid) + ":" + std::to_string(record.tid) +
               ":" + std::to_string(record.kernel_stack_id) + ":" +
               std::to_string(record.user_stack_id) + ":" + record.comm;
    }

    // BPF stack map 为 leaf→root；DataBatch 约定 root→leaf，因此倒序写入。
    static void AppendFrames(const std::vector<uint64_t>& addresses,
                             std::vector<StackFrame>* out) {
        out->reserve(addresses.size());
        for (auto it = addresses.rbegin(); it != addresses.rend(); ++it) {
            StackFrame frame;
            frame.address = *it;
            out->push_back(frame);
        }
    }

    std::shared_ptr<OnCpuProfileBackend> backend_;
    OnCpuProfileConfig config_;
    std::unordered_map<std::string, uint64_t> last_counts_;
    uint32_t interval_ms_ = 1000;
    bool configured_ = false;
    bool has_baseline_ = false;
    bool paused_ = false;
};

}  // namespace illuminator
