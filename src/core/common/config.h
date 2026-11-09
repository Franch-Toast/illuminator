// ============================================================================
// Illuminator 配置系统
// ============================================================================
//
// 本文件定义了配置结构：
// 1. ConfigValue — 扁平的键值对配置容器，支持嵌套 key 的点号表示法
//    设计目标：避免递归类型问题，简化跨语言边界的配置传递
// 2. GlobalConfig — 全局配置，包含日志、插件和引擎设置
//
// 设计理念：
// - ConfigValue 使用扁平化存储（string->string map），嵌套通过 "parent.child" 键名实现
// - 不引入复杂类型层级，方便序列化和反序列化（无论来源是 YAML/JSON/命令行）
// ============================================================================

#pragma once

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <cstdlib>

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
        if (it == values_.end()) return def;
        try { return std::stoll(it->second); }
        catch (...) { return def; }
    }

    // 读取为双精度浮点数
    [[nodiscard]] double AsDouble(double def = 0.0) const {
        auto it = values_.find("");
        if (it == values_.end()) return def;
        try { return std::stod(it->second); }
        catch (...) { return def; }
    }

    // 读取为字符串
    [[nodiscard]] std::string AsString(const std::string& def = "") const {
        auto it = values_.find("");
        return it != values_.end() ? it->second : def;
    }

    // 读取为布尔值（"true" 或 "1" 视作 true）
    [[nodiscard]] bool AsBool(bool def = false) const {
        auto it = values_.find("");
        if (it == values_.end()) return def;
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
        try { n = std::stoull(size_it->second); } catch (...) { return {}; }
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
    [[nodiscard]] const std::unordered_map<std::string, std::string>& Raw() const {
        return values_;
    }

private:
    std::unordered_map<std::string, std::string> values_;
};

// ---- EngineConfig: 管道引擎全局配置 ----
struct EngineConfig {
    uint32_t collect_pool_threads = 0;  // CollectPool 线程数（0 = auto: 2）
    uint32_t process_pool_threads = 0;  // ProcessPool 线程数（0 = auto: 2）
    uint32_t sink_pool_threads = 0;     // SinkPool 线程数（0 = auto: CPU核数/2）

    // 事件循环线程数。当前薄封装为单事件线程（TimerWheel 与 fd 监听共用），
    // 保留配置项用于预算校验和后续扩展，非 0/1 值会被视为需要重启宿主。
    uint32_t event_loop_threads = 1;
    // 管理线程数（PluginManager 串行推进配置/生命周期操作）。
    uint32_t management_threads = 1;
    // 插件实例上限与托管内存预算；0 表示不限制。
    size_t max_plugin_instances = 256;
    size_t managed_memory_bytes = 64 * 1024 * 1024;

    // 各数据池的硬容量（0 表示不限制）。插件调度器在池满时进入 Waiting。
    size_t collect_max_queue_items = 0;
    size_t process_max_queue_items = 0;
    size_t sink_max_queue_items = 0;
    size_t collect_max_in_flight = 0;
    size_t process_max_in_flight = 0;
    size_t sink_max_in_flight = 0;

    struct ChannelConfig {
        std::string size = "medium";            // small(1024) | medium(4096) | large(16384)
        std::string drop_policy = "drop_newest"; // drop_newest | drop_oldest
        double backpressure_high = 0.8;
        double backpressure_low = 0.2;
    } channel;
};

// ---- 配置驱动的插件实例声明 ----
//
// YAML 中的 plugins: 列表被解析成这些结构。PluginManager 按 type 从
// PluginRegistry 创建实例，再用 id 在 pipelines: 中引用。
struct PluginInstanceSpec {
    std::string id;                 // 实例唯一标识（pipeline 引用此值）
    std::string type;               // 注册表中的插件名，如 system_cpu
    ConfigValue config;             // 插件专属配置（扁平点号键）
    std::string run_mode = "shared";  // shared | dedicated（process 暂不支持）
    std::string desired_state = "running";  // running | stopped | paused
    uint32_t config_revision = 1;   // 期望配置版本，用于陈旧更新检测
};

// ---- 一条 Pipeline 的声明 ----
// processors/aggregator 可为空；sinks 至少一个。引用值均为 PluginInstanceSpec::id。
struct PipelineSpec {
    std::string name;
    std::string source;
    std::vector<std::string> processors;
    std::string aggregator;
    std::vector<std::string> sinks;
};

// ---- RuntimeConfig: 配置驱动的运行时描述 ----
// 只包含构建/启动所需内容；日志等宿主设置仍由 GlobalConfig 承载。
struct RuntimeConfig {
    uint32_t api_version = 1;
    EngineConfig engine;
    std::vector<PluginInstanceSpec> plugins;
    std::vector<PipelineSpec> pipelines;
};

// ---- GlobalConfig: 全局配置结构 ----
//
// 根级配置，包含整个 Illuminator 实例的配置信息
struct GlobalConfig {
    // 全局设置
    std::string log_level = "info";
    std::string log_file;                          // 日志文件路径（空 = 仅控制台）
    size_t log_max_size = 10 * 1024 * 1024;        // 单文件最大 10MB
    size_t log_max_files = 3;                      // 轮转文件数
    std::string data_dir = "./data";
    std::vector<std::string> plugin_dirs;
    // 管道引擎配置
    EngineConfig engine;

    // 配置驱动的运行时部分（plugins:/pipelines:/api_version）
    uint32_t api_version = 1;
    std::vector<PluginInstanceSpec> plugins;
    std::vector<PipelineSpec> pipelines;

    // 提取运行时描述，供 PluginManager::ApplyConfig 使用。
    RuntimeConfig ToRuntimeConfig() const {
        RuntimeConfig runtime;
        runtime.api_version = api_version;
        runtime.engine = engine;
        runtime.plugins = plugins;
        runtime.pipelines = pipelines;
        return runtime;
    }
};

}  // namespace illuminator
