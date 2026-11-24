// ============================================================================
// Illuminator 配置系统
// ============================================================================
//
// 本文件定义了配置结构：
// 1. ConfigValue — 扁平的键值对配置容器，支持嵌套 key 的点号表示法
//    设计目标：避免递归类型问题，简化跨语言边界的配置传递
// 2. GlobalConfig — 全局配置，包含日志、业务 Pipeline 和引擎设置
//
// 设计理念：
// - ConfigValue 使用扁平化存储（string->string map），嵌套通过 "parent.child"
// 键名实现
// - 不引入复杂类型层级，方便序列化和反序列化（无论来源是 YAML/JSON/命令行）
// ============================================================================

#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <cstdlib>
#include <cmath>

#include "core/common/status.h"

namespace illuminator {

// ---- ConfigValue: 扁平化键值配置容器 ----
//
// 核心设计：所有配置最终展开为 string → string 的映射表。
// 嵌套配置通过点号（.）连接键名：
//   engine.channel.size → {"engine.channel.size": "medium"}
//
// 支持方便的读写操作：
// - config.Set("key", value);               写入标量值
// - auto sub = config["parent"];             读取子值（带点号前缀解析）
// - config["key"].AsInt(default);           读取并转换类型
class ConfigValue {
   public:
    ConfigValue() = default;

    ConfigValue(int64_t v) { values_[""] = std::to_string(v); }
    ConfigValue(const char* v) { values_[""] = v; }
    ConfigValue(std::string v) { values_[""] = std::move(v); }

    void Set(const std::string& key, const std::string& value) {
        values_[key] = value;
    }

    void Set(const std::string& key, const char* value) {
        values_[key] = value;
    }

    void Set(const std::string& key, int64_t value) {
        values_[key] = std::to_string(value);
    }

    // ---- 下标运算符：只读取子配置 ----
    [[nodiscard]] ConfigValue operator[](const std::string& key) const {
        ConfigValue child;
        auto it = values_.find(key);
        if (it != values_.end()) {
            child.values_[""] = it->second;
        }
        std::string prefix = key + ".";
        for (auto& [k, v] : values_) {
            if (k.substr(0, prefix.size()) == prefix) {
                child.values_[k.substr(prefix.size())] = v;
            }
        }
        return child;
    }

    // ---- 值查询方法 ----

    // 判断配置是否为空（无任何键值对）
    [[nodiscard]] bool IsNull() const { return values_.empty(); }

    // 读取为 64 位整数（失败时返回默认值）
    [[nodiscard]] int64_t AsInt(int64_t def = 0) const {
        auto it = values_.find("");
        if (it == values_.end())
            return def;
        try {
            return std::stoll(it->second);
        } catch (...) {
            return def;
        }
    }

    // 读取为双精度浮点数
    [[nodiscard]] double AsDouble(double def = 0.0) const {
        auto it = values_.find("");
        if (it == values_.end())
            return def;
        try {
            return std::stod(it->second);
        } catch (...) {
            return def;
        }
    }

    // 读取为字符串
    [[nodiscard]] std::string AsString(const std::string& def = "") const {
        auto it = values_.find("");
        return it != values_.end() ? it->second : def;
    }

    // 读取为布尔值（"true" 或 "1" 视作 true）
    [[nodiscard]] bool AsBool(bool def = false) const {
        auto it = values_.find("");
        if (it == values_.end())
            return def;
        return it->second == "true" || it->second == "1";
    }

    // 读取为字符串列表（从索引化存储 "0","1",... 中恢复）
    [[nodiscard]] std::vector<std::string> AsList() const {
        auto size_it = values_.find("_size");
        if (size_it == values_.end()) {
            auto scalar = values_.find("");
            if (scalar != values_.end() && !scalar->second.empty()) {
                return {scalar->second};
            }
            return {};
        }
        size_t n = 0;
        try {
            n = std::stoull(size_it->second);
        } catch (...) {
            return {};
        }
        std::vector<std::string> result;
        result.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            auto it = values_.find(std::to_string(i));
            if (it != values_.end()) {
                result.push_back(it->second);
            }
        }
        return result;
    }

    // 获取原始映射表（用于遍历）
    [[nodiscard]] const std::unordered_map<std::string, std::string>& Raw()
        const {
        return values_;
    }

   private:
    std::unordered_map<std::string, std::string> values_;
};

// ---- EngineConfig: 管道引擎全局配置 ----
struct EngineConfig {
    uint32_t process_pool_threads = 0;  // ProcessPool 线程数（0 = auto: 2）
    uint32_t sink_pool_threads = 0;     // SinkPool 线程数（0 = 默认 2）

    // 事件循环线程数。当前薄封装为单事件线程（定时器与 fd 监听共用），
    // 保留配置项用于预算校验和后续扩展，当前只接受 1。
    uint32_t event_loop_threads = 1;
    // 管理线程数（PipelineManager 串行推进配置/生命周期操作）。
    uint32_t management_threads = 1;
    // 业务 Pipeline 实例上限；0 表示不限制。
    size_t max_pipeline_instances = 256;
    // 预留全局托管预算，当前尚未执行全局内存准入。
    size_t managed_memory_bytes = 64 * 1024 * 1024;

    // 各数据池的硬容量（0 表示不限制）。Pipeline 在池满时进入 Waiting。
    size_t process_max_queue_items = 0;
    size_t sink_max_queue_items = 0;
    size_t process_max_in_flight = 0;
    size_t sink_max_in_flight = 0;

    struct ChannelConfig {
        std::string size =
            "medium";  // small(1024) | medium(4096) | large(16384)
        std::string drop_policy = "drop_newest";  // drop_newest | drop_oldest
        // 队列压力观测的高低水位，不阻塞上游线程。
        double backpressure_high = 0.8;
        double backpressure_low = 0.2;
    } channel;
};

// YAML 与程序化配置共用引擎约束，避免绕过文件加载器后静默回退默认值。
inline Status ValidateEngineConfig(const EngineConfig& c) {
    const auto& q = c.channel;
    if (c.event_loop_threads != 1 || c.management_threads != 1)
        return Status::Error(StatusCode::kInvalidArgument,
                             "one event and management thread required");
    if (q.size != "small" && q.size != "medium" && q.size != "large")
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid channel size");
    if (q.drop_policy != "drop_newest" && q.drop_policy != "drop_oldest")
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid drop policy");
    if (!std::isfinite(q.backpressure_low) ||
        !std::isfinite(q.backpressure_high) || q.backpressure_low < 0 ||
        q.backpressure_high > 1 || q.backpressure_low >= q.backpressure_high)
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid backpressure thresholds");
    return Status::Ok();
}

// 输出属于一个 Pipeline，不与其他 Pipeline 共享可变状态，也不暴露独立业务启停。
struct OutputSpec {
    std::string id, type;
    ConfigValue config;
};
// 一个声明就是一个完整业务 Pipeline；内部处理流程由 Pipeline 代码定义。
struct PipelineSpec {
    std::string id, type;
    ConfigValue config;
    std::string desired_state = "running";
    uint32_t config_revision = 1;
    std::vector<OutputSpec> outputs;
};
struct RuntimeConfig {
    uint32_t api_version = 4;
    EngineConfig engine;
    std::vector<PipelineSpec> pipelines;
};
struct GlobalConfig {
    std::string log_level = "info", log_file;
    size_t log_max_size = 10 * 1024 * 1024, log_max_files = 3;
    std::string data_dir = "./data";
    std::vector<std::string> pipeline_dirs;
    EngineConfig engine;
    uint32_t api_version = 4;
    std::vector<PipelineSpec> pipelines;
    // 宿主日志与动态库搜索目录不进入业务运行配置。
    RuntimeConfig ToRuntimeConfig() const {
        RuntimeConfig c;
        c.api_version = api_version;
        c.engine = engine;
        c.pipelines = pipelines;
        return c;
    }
};
}  // namespace illuminator
