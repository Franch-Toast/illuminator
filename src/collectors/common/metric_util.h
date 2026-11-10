// ============================================================================
// metric_util — 指标采集组件的公共小工具
// ============================================================================
//
// 五个 /proc 采集组件共享的少量辅助函数，避免在每处重复“把字符串拷贝到
// Arena、设置 labels/fields、校验配置键”这类样板代码。
//
// 设计约束：
//   - 只在采集路径（低频，通常 1s 一次）使用，不追求极致内存效率；
//   - 字符串一律通过 DataBatch::InternString 放进 Arena，Record 里的
//     string_view 因此与批次生命周期一致；
//   - 配置读取失败返回结构化 Status，不静默使用默认值掩盖拼写错误。
// ============================================================================

#pragma once

#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/common/config.h"
#include "core/common/data_batch.h"
#include "core/common/status.h"

namespace illuminator {

// 一条记录的标签集合：key/value 均为拥有所有权的字符串。
using MetricLabels = std::vector<std::pair<std::string, std::string>>;

// 创建指标批次并写入基础元数据。
inline DataBatchPtr NewMetricBatch(uint32_t interval_ms,
                                   const char* plugin_name) {
    auto batch = std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
    batch->SetMeta("plugin", plugin_name);
    batch->SetMeta("interval_ms", std::to_string(interval_ms));
    return batch;
}

// 添加一条记录：所有标签字符串内部化到批次 Arena。
inline Record& AddMetricRecord(DataBatch& batch, const MetricLabels& labels) {
    Record& record = batch.AddRecord();
    record.labels.reserve(labels.size());
    for (const auto& [key, value] : labels) {
        record.labels.push_back(
            {batch.InternString(key), batch.InternString(value)});
    }
    return record;
}

// 设置字段：字符串值同样内部化，数值类型原样保存。
inline void PutMetricField(DataBatch& batch, Record& record,
                           std::string_view key, FieldValue value) {
    if (auto* text = std::get_if<std::string_view>(&value)) {
        value = batch.InternString(*text);
    }
    record.fields[batch.InternString(key)] = std::move(value);
}

// 检查配置中是否显式出现某个键（用于区分“未配置”和“配置为空”）。
inline bool HasConfigKey(const ConfigValue& config, const std::string& key) {
    return config.Raw().find(key) != config.Raw().end();
}

// 校验配置只包含允许的顶层键。allowed 中的键允许带子键
// （如 "devices._size"、"devices.0" 都归到 "devices"）。
// 空键 "" 表示 ConfigValue 作为标量使用，采集组件不允许这种形式。
inline Status ValidateConfigKeys(const ConfigValue& config,
                                 std::initializer_list<const char*> allowed,
                                 const char* plugin_name) {
    for (const auto& entry : config.Raw()) {
        const std::string& key = entry.first;
        if (key.empty()) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                std::string(plugin_name) + ": configuration must be a map");
        }
        std::string base = key.substr(0, key.find('.'));
        bool known = false;
        for (const char* candidate : allowed) {
            if (base == candidate) {
                known = true;
                break;
            }
        }
        if (!known) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 std::string(plugin_name) +
                                     ": unknown config key '" + key + "'");
        }
    }
    return Status::Ok();
}

// 解析并校验采集间隔。允许范围 50ms ~ 60s：过小会放大 /proc 读取开销，
// 过大则失去实时性；越界视为配置错误而不是静默截断。
inline Status ParseIntervalMs(const ConfigValue& config, uint32_t default_ms,
                              uint32_t* out) {
    int64_t value = config["interval_ms"].AsInt(default_ms);
    if (value < 50 || value > 60000) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "interval_ms must be within [50, 60000]");
    }
    *out = static_cast<uint32_t>(value);
    return Status::Ok();
}

// 两次单调时间之间经过的秒数；非正差值返回 0，调用方据此跳过速率计算。
inline double ElapsedSeconds(std::chrono::steady_clock::time_point from,
                             std::chrono::steady_clock::time_point to) {
    auto delta =
        std::chrono::duration_cast<std::chrono::nanoseconds>(to - from);
    if (delta.count() <= 0)
        return 0.0;
    return static_cast<double>(delta.count()) / 1e9;
}

// 计算百分比并夹在 [0, 100]：/proc 计数器理论上单调，但热插拔、重启或
// 快照错位可能产生异常差值，采集端应保持输出合法。
inline double Percent(uint64_t part, uint64_t total) {
    if (total == 0)
        return 0.0;
    double value =
        100.0 * static_cast<double>(part) / static_cast<double>(total);
    if (value < 0.0)
        return 0.0;
    if (value > 100.0)
        return 100.0;
    return value;
}

}  // namespace illuminator
