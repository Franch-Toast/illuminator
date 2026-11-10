// ============================================================================
// Illuminator JSON 序列化 — 基于 nlohmann/json
// ============================================================================
//
// 提供 DataBatch、Record、StackSample 数据类型到 JSON 的序列化。
// 替代原 main.cc 中手写 ostringstream 拼接方式。
// ============================================================================

#pragma once

#include <chrono>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/common/data_batch.h"

namespace illuminator {

using json = nlohmann::json;

// 按 variant 实际类型输出 JSON 标量；string_view 在此复制，避免依赖 Arena
// 生命周期。
inline json FieldValueToJson(const FieldValue& fv) {
    if (auto* b = std::get_if<bool>(&fv))
        return *b;
    if (auto* i = std::get_if<int64_t>(&fv))
        return *i;
    if (auto* u = std::get_if<uint64_t>(&fv))
        return *u;
    if (auto* d = std::get_if<double>(&fv))
        return *d;
    if (auto* sv = std::get_if<std::string_view>(&fv))
        return std::string(sv->data(), sv->size());
    return nullptr;
}

// 原始地址始终保留；缺少符号时省略空名称，离线工具仍能回退显示 IP。
inline json StackFrameToJson(const StackFrame& f) {
    json j;
    j["address"] = f.address;
    if (!f.function_name.empty())
        j["function_name"] = std::string(f.function_name);
    if (!f.module_name.empty())
        j["module_name"] = std::string(f.module_name);
    return j;
}

// 保持 root→leaf 帧序，不在序列化阶段重新排序调用栈。
inline json StackFramesToJson(const std::vector<StackFrame>& frames) {
    json arr = json::array();
    for (auto& f : frames)
        arr.push_back(StackFrameToJson(f));
    return arr;
}

// 序列化聚合采样计数和可选 Off-CPU 时长；时间统一输出为毫秒。
inline json StackSampleToJson(const StackSample& s) {
    json j;
    j["timestamp"] = TimestampToNanos(s.timestamp) / 1000000;
    j["pid"] = s.pid;
    j["tid"] = s.tid;
    j["cpu"] = s.cpu;
    j["count"] = s.count;
    j["comm"] = std::string(s.comm);
    j["type"] = static_cast<int>(s.sample_type);
    if (s.duration_ns > 0)
        j["duration_ns"] = s.duration_ns;
    j["kernel_stack"] = StackFramesToJson(s.kernel_stack);
    j["user_stack"] = StackFramesToJson(s.user_stack);
    return j;
}

// 标签和值分别编码，字段值保持数值类型，便于后续聚合与筛选。
inline json RecordToJson(const Record& rec) {
    json j;
    j["timestamp"] = TimestampToNanos(rec.timestamp) / 1000000;

    json labels = json::object();
    for (auto& l : rec.labels)
        labels[std::string(l.key)] = std::string(l.value);
    j["labels"] = std::move(labels);

    json fields = json::object();
    for (auto& [k, v] : rec.fields)
        fields[std::string(k)] = FieldValueToJson(v);
    j["fields"] = std::move(fields);
    return j;
}

// 逐条写出指标记录，保持采集顺序。
inline json RecordsToJsonArray(const DataBatch& batch) {
    json arr = json::array();
    for (auto& rec : batch.records())
        arr.push_back(RecordToJson(rec));
    return arr;
}

// 逐条写出剖析样本；与普通 Record 数组互不混淆。
inline json StackSamplesToJsonArray(const DataBatch& batch) {
    json arr = json::array();
    for (auto& s : batch.stack_samples())
        arr.push_back(StackSampleToJson(s));
    return arr;
}

// 完整批次入口：包含历史业务流名称、会话/配置身份及业务数据。
inline std::string BatchToJson(const DataBatch& batch,
                               const std::string& pipeline) {
    json j;
    j["pipeline"] = pipeline;
    // ILR v1 保留 records/stack_samples 的原有结构，新增可选关联字段。
    // 只在内存中设置身份而不落盘，会使离线分析无法区分会话与配置口径。
    j["metadata"] = batch.metadata();
    j["sequence"] = batch.sequence();
    j["source_plugin_id"] = batch.source_plugin_id();
    j["source_instance_version"] = batch.source_instance_version();
    j["source_config_revision"] = batch.source_config_revision();
    j["producer_plugin_id"] = batch.producer_plugin_id();
    j["producer_config_revision"] = batch.producer_config_revision();
    j["pipeline_version"] = batch.pipeline_version();
    j["records"] = RecordsToJsonArray(batch);

    if (!batch.stack_samples().empty())
        j["stack_samples"] = StackSamplesToJsonArray(batch);

    return j.dump();
}

}  // namespace illuminator
