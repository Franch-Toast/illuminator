// ============================================================================
// Illuminator YAML 配置加载器 — 从 YAML 文件/字符串解析全局配置
// ============================================================================
//
// 本文件实现了将 YAML 配置文件解析为 GlobalConfig 结构体的功能。
// 使用 yaml-cpp 库进行 YAML 节点树解析，再递归转换为内部配置格式。
//
// 核心功能：
// ==========
// 1. LoadFromFile(path)  — 从 YAML 文件加载配置
// 2. LoadFromString(str)  — 从 YAML 字符串加载配置（用于测试和内联配置）
//
// 配置结构映射：
// ==============
// YAML 文件中的结构对应关系：
//   global.log_level    -> GlobalConfig.log_level
//   global.data_dir     -> GlobalConfig.data_dir
//   global.plugin_dirs  -> GlobalConfig.plugin_dirs
//   engine.*            -> GlobalConfig.engine
// ============================================================================

#pragma once

#include <cstdint>
#include <fstream>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <yaml-cpp/yaml.h>

#include "core/common/config.h"
#include "core/common/logging.h"
#include "core/common/status.h"

namespace illuminator {

class YamlConfigLoader {
public:
    // ---- 从 YAML 文件加载配置 ----
    // 参数: path - YAML 配置文件的路径
    // 返回: StatusOr<GlobalConfig>，失败时返回 YAML 解析错误
    static StatusOr<GlobalConfig> LoadFromFile(const std::string& path) {
        try {
            YAML::Node root = YAML::LoadFile(path);
            auto root_check = ValidateRootKeys(root);
            if (!root_check.ok()) return root_check;
            Status parse_error;
            auto config = ParseConfig(root, &parse_error);
            if (!parse_error.ok()) return parse_error;
            auto valid = ValidateConfig(config);
            if (!valid.ok()) return valid;
            valid = ValidateRuntime(config);
            if (!valid.ok()) return valid;
            return config;
        } catch (const YAML::Exception& e) {
            return Status::Error(StatusCode::kInvalidArgument,
                std::string("YAML parse error: ") + e.what());
        }
    }

    static StatusOr<GlobalConfig> LoadFromString(const std::string& yaml_str) {
        try {
            YAML::Node root = YAML::Load(yaml_str);
            auto root_check = ValidateRootKeys(root);
            if (!root_check.ok()) return root_check;
            Status parse_error;
            auto config = ParseConfig(root, &parse_error);
            if (!parse_error.ok()) return parse_error;
            auto valid = ValidateConfig(config);
            if (!valid.ok()) return valid;
            valid = ValidateRuntime(config);
            if (!valid.ok()) return valid;
            return config;
        } catch (const YAML::Exception& e) {
            return Status::Error(StatusCode::kInvalidArgument,
                std::string("YAML parse error: ") + e.what());
        }
    }

private:
    // ---- 语义校验：检查配置的合法性 ----
    static Status ValidateConfig(const GlobalConfig& cfg) {
        static const std::set<std::string> kValidLogLevels =
            {"trace", "debug", "info", "warn", "error"};
        if (!kValidLogLevels.count(cfg.log_level)) {
            return Status::Error(StatusCode::kInvalidArgument,
                "Invalid log_level '" + cfg.log_level +
                "'; valid: trace, debug, info, warn, error");
        }

        static const std::set<std::string> kValidChannelSizes =
            {"small", "medium", "large"};
        if (!kValidChannelSizes.count(cfg.engine.channel.size)) {
            return Status::Error(StatusCode::kInvalidArgument,
                "Invalid channel.size '" + cfg.engine.channel.size +
                "'; valid: small, medium, large");
        }

        static const std::set<std::string> kValidDropPolicies =
            {"drop_newest", "drop_oldest"};
        if (!kValidDropPolicies.count(cfg.engine.channel.drop_policy)) {
            return Status::Error(StatusCode::kInvalidArgument,
                "Invalid channel.drop_policy '" + cfg.engine.channel.drop_policy +
                "'; valid: drop_newest, drop_oldest");
        }

        if (cfg.engine.channel.backpressure_high <=
            cfg.engine.channel.backpressure_low) {
            return Status::Error(StatusCode::kInvalidArgument,
                "backpressure_high must be > backpressure_low");
        }

        if (cfg.engine.channel.backpressure_high > 1.0 ||
            cfg.engine.channel.backpressure_low < 0.0) {
            return Status::Error(StatusCode::kInvalidArgument,
                "backpressure thresholds must be in [0.0, 1.0]");
        }

        return Status::Ok();
    }

    // ---- 解析根节点为 GlobalConfig ----
    static GlobalConfig ParseConfig(const YAML::Node& root, Status* error) {
        GlobalConfig config;

        // 解析 [global] 节
        if (auto global = root["global"]) {
            if (global["log_level"])
                config.log_level = global["log_level"].as<std::string>();
            if (global["log_file"])
                config.log_file = global["log_file"].as<std::string>();
            if (global["log_max_size"])
                config.log_max_size = global["log_max_size"].as<size_t>(10485760);
            if (global["log_max_files"])
                config.log_max_files = global["log_max_files"].as<size_t>(3);
            if (global["data_dir"])
                config.data_dir = global["data_dir"].as<std::string>();
            if (global["plugin_dirs"]) {
                for (const auto& dir : global["plugin_dirs"])
                    config.plugin_dirs.push_back(dir.as<std::string>());
            }
        }

        // 解析 [engine] 节
        if (auto engine = root["engine"]) {
            if (engine["collect_pool_threads"])
                config.engine.collect_pool_threads =
                    engine["collect_pool_threads"].as<unsigned>(0);
            if (engine["sink_pool_threads"])
                config.engine.sink_pool_threads =
                    engine["sink_pool_threads"].as<unsigned>(0);
            if (engine["process_pool_threads"])
                config.engine.process_pool_threads =
                    engine["process_pool_threads"].as<unsigned>(0);
            if (engine["event_loop_threads"])
                config.engine.event_loop_threads =
                    engine["event_loop_threads"].as<unsigned>(1);
            if (engine["management_threads"])
                config.engine.management_threads =
                    engine["management_threads"].as<unsigned>(1);
            if (engine["max_plugin_instances"])
                config.engine.max_plugin_instances =
                    engine["max_plugin_instances"].as<size_t>(256);
            if (engine["managed_memory_bytes"])
                config.engine.managed_memory_bytes =
                    engine["managed_memory_bytes"].as<size_t>(
                        64 * 1024 * 1024);
            if (engine["collect_max_queue_items"])
                config.engine.collect_max_queue_items =
                    engine["collect_max_queue_items"].as<size_t>(0);
            if (engine["process_max_queue_items"])
                config.engine.process_max_queue_items =
                    engine["process_max_queue_items"].as<size_t>(0);
            if (engine["sink_max_queue_items"])
                config.engine.sink_max_queue_items =
                    engine["sink_max_queue_items"].as<size_t>(0);
            if (engine["collect_max_in_flight"])
                config.engine.collect_max_in_flight =
                    engine["collect_max_in_flight"].as<size_t>(0);
            if (engine["process_max_in_flight"])
                config.engine.process_max_in_flight =
                    engine["process_max_in_flight"].as<size_t>(0);
            if (engine["sink_max_in_flight"])
                config.engine.sink_max_in_flight =
                    engine["sink_max_in_flight"].as<size_t>(0);
            if (auto ch = engine["channel"]) {
                if (ch["size"])
                    config.engine.channel.size = ch["size"].as<std::string>("medium");
                if (ch["drop_policy"])
                    config.engine.channel.drop_policy =
                        ch["drop_policy"].as<std::string>("drop_newest");
                if (ch["backpressure_high"])
                    config.engine.channel.backpressure_high =
                        ch["backpressure_high"].as<double>(0.8);
                if (ch["backpressure_low"])
                    config.engine.channel.backpressure_low =
                        ch["backpressure_low"].as<double>(0.2);
            }
        }

        if (root["api_version"])
            config.api_version = root["api_version"].as<uint32_t>(1);
        Status plugins = ParsePlugins(root, &config);
        if (!plugins.ok()) {
            // ParseConfig 负责返回值，错误通过 error 输出给调用方。
            *error = plugins;
            return config;
        }
        Status pipelines = ParsePipelines(root, &config);
        if (!pipelines.ok()) *error = pipelines;
        return config;
    }

    // ---- 顶层键校验 ----
    static Status ValidateRootKeys(const YAML::Node& root) {
        if (!root.IsMap()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "configuration root must be a map");
        }
        static const std::set<std::string> kAllowed = {
            "api_version", "global", "engine", "plugins", "pipelines"};
        for (const auto& entry : root) {
            if (!entry.first.IsScalar()) {
                return Status::Error(StatusCode::kInvalidArgument,
                                     "configuration root keys must be strings");
            }
            const std::string key = entry.first.Scalar();
            if (kAllowed.count(key) == 0) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "unknown top-level config key '" + key + "'");
            }
        }
        return Status::Ok();
    }

    // ---- YAML 任意子树 → 扁平 ConfigValue（点号键 + 序列索引） ----
    static void FlattenYaml(const YAML::Node& node, const std::string& prefix,
                            ConfigValue* out) {
        if (!node || !out) return;
        if (node.IsMap()) {
            for (const auto& entry : node) {
                if (!entry.first.IsScalar()) continue;
                const std::string key = entry.first.Scalar();
                const std::string path =
                    prefix.empty() ? key : prefix + "." + key;
                FlattenYaml(entry.second, path, out);
            }
            return;
        }
        if (node.IsSequence()) {
            const std::string size_key =
                prefix.empty() ? "_size" : prefix + "._size";
            out->Set(size_key, static_cast<int64_t>(node.size()));
            for (size_t i = 0; i < node.size(); ++i) {
                const std::string path =
                    (prefix.empty() ? std::string() : prefix + ".") +
                    std::to_string(i);
                FlattenYaml(node[i], path, out);
            }
            return;
        }
        if (node.IsScalar() && !prefix.empty()) {
            out->Set(prefix, node.Scalar());
        }
    }

    static Status RequireScalar(const YAML::Node& node, const std::string& path,
                                std::string* out) {
        if (!node || !node.IsScalar()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 path + " must be a scalar");
        }
        *out = node.Scalar();
        return Status::Ok();
    }

    static Status ParsePlugins(const YAML::Node& root, GlobalConfig* config) {
        const YAML::Node plugins = root["plugins"];
        if (!plugins) return Status::Ok();
        if (!plugins.IsSequence()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "plugins must be a sequence");
        }
        static const std::set<std::string> kAllowed = {
            "id", "type", "config", "run_mode", "desired_state",
            "config_revision"};
        std::unordered_set<std::string> ids;
        for (size_t i = 0; i < plugins.size(); ++i) {
            const YAML::Node item = plugins[i];
            if (!item.IsMap()) {
                return Status::Error(StatusCode::kInvalidArgument,
                                     "plugins[" + std::to_string(i) +
                                         "] must be a map");
            }
            for (const auto& entry : item) {
                const std::string key =
                    entry.first.IsScalar() ? entry.first.Scalar() : "";
                if (kAllowed.count(key) == 0) {
                    return Status::Error(
                        StatusCode::kInvalidArgument,
                        "plugins[" + std::to_string(i) +
                            "] has unknown key '" + key + "'");
                }
            }
            PluginInstanceSpec spec;
            Status status = RequireScalar(item["id"],
                                          "plugins[" + std::to_string(i) + "].id",
                                          &spec.id);
            if (!status.ok()) return status;
            status = RequireScalar(
                item["type"],
                "plugins[" + std::to_string(i) + "].type", &spec.type);
            if (!status.ok()) return status;
            if (spec.id.empty() || spec.type.empty()) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "plugins[" + std::to_string(i) +
                        "] requires non-empty id and type");
            }
            if (!ids.insert(spec.id).second) {
                return Status::Error(StatusCode::kAlreadyExists,
                                     "duplicate plugin id '" + spec.id + "'");
            }
            FlattenYaml(item["config"], "", &spec.config);

            if (item["run_mode"])
                status = RequireScalar(item["run_mode"],
                                       "plugins[" + std::to_string(i) +
                                           "].run_mode", &spec.run_mode);
            if (!status.ok()) return status;
            if (spec.run_mode != "shared" && spec.run_mode != "dedicated") {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "plugin '" + spec.id + "' run_mode must be shared or "
                    "dedicated");
            }
            if (item["desired_state"])
                status = RequireScalar(item["desired_state"],
                                       "plugins[" + std::to_string(i) +
                                           "].desired_state",
                                       &spec.desired_state);
            if (!status.ok()) return status;
            if (spec.desired_state != "running" &&
                spec.desired_state != "stopped" &&
                spec.desired_state != "paused") {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "plugin '" + spec.id +
                        "' desired_state must be running, stopped or paused");
            }
            if (item["config_revision"]) {
                try {
                    spec.config_revision =
                        item["config_revision"].as<uint32_t>();
                } catch (const YAML::Exception&) {
                    return Status::Error(
                        StatusCode::kInvalidArgument,
                        "plugin '" + spec.id +
                            "' config_revision must be an unsigned integer");
                }
            }
            config->plugins.push_back(std::move(spec));
        }
        return Status::Ok();
    }

    static Status ParseStringList(const YAML::Node& node,
                                  const std::string& path,
                                  std::vector<std::string>* out) {
        if (!node) return Status::Ok();
        if (!node.IsSequence()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 path + " must be a sequence");
        }
        for (size_t i = 0; i < node.size(); ++i) {
            std::string value;
            Status status =
                RequireScalar(node[i], path + "[" + std::to_string(i) + "]",
                              &value);
            if (!status.ok()) return status;
            out->push_back(std::move(value));
        }
        return Status::Ok();
    }

    static Status ParsePipelines(const YAML::Node& root, GlobalConfig* config) {
        const YAML::Node pipelines = root["pipelines"];
        if (!pipelines) return Status::Ok();
        if (!pipelines.IsSequence()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "pipelines must be a sequence");
        }
        static const std::set<std::string> kAllowed = {
            "name", "source", "processors", "aggregator", "sinks"};
        std::unordered_set<std::string> names;
        std::unordered_map<std::string, const PluginInstanceSpec*> by_id;
        for (const auto& spec : config->plugins) by_id[spec.id] = &spec;
        std::unordered_set<std::string> used;

        for (size_t i = 0; i < pipelines.size(); ++i) {
            const YAML::Node item = pipelines[i];
            if (!item.IsMap()) {
                return Status::Error(StatusCode::kInvalidArgument,
                                     "pipelines[" + std::to_string(i) +
                                         "] must be a map");
            }
            for (const auto& entry : item) {
                const std::string key =
                    entry.first.IsScalar() ? entry.first.Scalar() : "";
                if (kAllowed.count(key) == 0) {
                    return Status::Error(
                        StatusCode::kInvalidArgument,
                        "pipelines[" + std::to_string(i) +
                            "] has unknown key '" + key + "'");
                }
            }
            PipelineSpec spec;
            Status status = RequireScalar(
                item["name"],
                "pipelines[" + std::to_string(i) + "].name", &spec.name);
            if (!status.ok()) return status;
            status = RequireScalar(
                item["source"],
                "pipelines[" + std::to_string(i) + "].source", &spec.source);
            if (!status.ok()) return status;
            if (spec.name.empty() || spec.source.empty()) {
                return Status::Error(
                    StatusCode::kInvalidArgument,
                    "pipelines[" + std::to_string(i) +
                        "] requires non-empty name and source");
            }
            if (!names.insert(spec.name).second) {
                return Status::Error(StatusCode::kAlreadyExists,
                                     "duplicate pipeline name '" + spec.name +
                                         "'");
            }
            status = ParseStringList(item["processors"],
                                     "pipelines[" + std::to_string(i) +
                                         "].processors",
                                     &spec.processors);
            if (!status.ok()) return status;
            if (item["aggregator"]) {
                status = RequireScalar(item["aggregator"],
                                       "pipelines[" + std::to_string(i) +
                                           "].aggregator",
                                       &spec.aggregator);
                if (!status.ok()) return status;
            }
            status = ParseStringList(item["sinks"],
                                     "pipelines[" + std::to_string(i) +
                                         "].sinks",
                                     &spec.sinks);
            if (!status.ok()) return status;
            if (spec.sinks.empty()) {
                return Status::Error(StatusCode::kInvalidArgument,
                                     "pipeline '" + spec.name +
                                         "' requires at least one sink");
            }

            // 引用校验：确认 id 存在且未被多条 pipeline/多个角色复用。
            // 插件 type 与 pipeline 角色的匹配需要查询 PluginRegistry，
            // 由 PluginManager::ApplyConfig 完成。
            auto check_ref = [&](const std::string& id,
                                 const std::string& path) -> Status {
                if (by_id.find(id) == by_id.end()) {
                    return Status::Error(
                        StatusCode::kNotFound,
                        path + " references unknown plugin '" + id + "'");
                }
                if (!used.insert(id).second) {
                    return Status::Error(
                        StatusCode::kConflict,
                        "plugin '" + id +
                            "' is referenced by more than one pipeline/role");
                }
                return Status::Ok();
            };
            const std::string prefix = "pipeline '" + spec.name + "'";
            status = check_ref(spec.source, prefix + " source");
            if (!status.ok()) return status;
            for (size_t p = 0; p < spec.processors.size(); ++p) {
                status = check_ref(spec.processors[p],
                                   prefix + " processors[" +
                                       std::to_string(p) + "]");
                if (!status.ok()) return status;
            }
            if (!spec.aggregator.empty()) {
                status = check_ref(spec.aggregator, prefix + " aggregator");
                if (!status.ok()) return status;
            }
            for (size_t s = 0; s < spec.sinks.size(); ++s) {
                status = check_ref(spec.sinks[s],
                                   prefix + " sinks[" + std::to_string(s) +
                                       "]");
                if (!status.ok()) return status;
            }
            config->pipelines.push_back(std::move(spec));
        }
        return Status::Ok();
    }

    static Status ValidateRuntime(const GlobalConfig& config) {
        if (config.api_version != 1) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "unsupported api_version " +
                                     std::to_string(config.api_version));
        }
        return Status::Ok();
    }
};

}  // namespace illuminator
