// API 4 配置入口：严格校验宿主字段，再把 Pipeline 专属配置展开为点号键。
// 不自动猜测旧拓扑的业务含义；API 1/2/3 必须迁移为 pipelines + outputs。
#pragma once
#include <cmath>
#include <set>
#include <string>
#include <unordered_set>
#include <yaml-cpp/yaml.h>
#include "core/common/config.h"
namespace illuminator {
class YamlConfigLoader {
   public:
    static StatusOr<GlobalConfig> LoadFromFile(const std::string& path) {
        try {
            return Parse(YAML::LoadFile(path));
        } catch (const std::exception& e) {
            return Invalid(e.what());
        }
    }
    static StatusOr<GlobalConfig> LoadFromString(const std::string& text) {
        try {
            return Parse(YAML::Load(text));
        } catch (const std::exception& e) {
            return Invalid(e.what());
        }
    }

   private:
    static Status Invalid(const std::string& text) {
        return Status::Error(StatusCode::kInvalidArgument, text);
    }
    // 宿主层拒绝拼错的字段；Pipeline config 的键由具体 Pipeline 验证。
    static void Keys(const YAML::Node& n, const std::set<std::string>& allowed,
                     const std::string& path) {
        if (!n || !n.IsMap())
            throw std::runtime_error(path + " must be a map");
        for (const auto& e : n)
            if (!e.first.IsScalar() || !allowed.count(e.first.Scalar()))
                throw std::runtime_error(
                    path + ": unknown key; API 4 uses pipelines/outputs");
    }
    static void Flatten(const YAML::Node& n, const std::string& prefix,
                        ConfigValue* out) {
        if (!n || n.IsNull())
            return;
        if (n.IsMap()) {
            for (const auto& e : n) {
                if (!e.first.IsScalar())
                    throw std::runtime_error("config key must be scalar");
                Flatten(e.second,
                        prefix.empty() ? e.first.Scalar()
                                       : prefix + "." + e.first.Scalar(),
                        out);
            }
        } else if (n.IsSequence()) {
            out->Set(prefix.empty() ? "_size" : prefix + "._size",
                     int64_t(n.size()));
            for (size_t i = 0; i < n.size(); ++i)
                Flatten(n[i],
                        prefix.empty() ? std::to_string(i)
                                       : prefix + "." + std::to_string(i),
                        out);
        } else if (n.IsScalar())
            out->Set(prefix, n.Scalar());
    }
    static std::string Required(const YAML::Node& n, const char* key) {
        if (!n[key] || !n[key].IsScalar() || n[key].Scalar().empty())
            throw std::runtime_error(std::string("missing nonempty ") + key);
        return n[key].Scalar();
    }
    static StatusOr<GlobalConfig> Parse(const YAML::Node& root) {
        Keys(root, {"api_version", "global", "engine", "pipelines"}, "root");
        GlobalConfig c;
        if (root["api_version"])
            c.api_version = root["api_version"].as<uint32_t>();
        if (c.api_version != 4)
            return Invalid(
                "api_version must be 4; migrate plugins/pipelines to "
                "pipelines/outputs");
        if (auto g = root["global"]) {
            Keys(g,
                 {"log_level", "log_file", "log_max_size", "log_max_files",
                  "data_dir", "pipeline_dirs"},
                 "global");
            if (g["log_level"])
                c.log_level = g["log_level"].as<std::string>();
            if (g["log_file"])
                c.log_file = g["log_file"].as<std::string>();
            if (g["log_max_size"])
                c.log_max_size = g["log_max_size"].as<size_t>();
            if (g["log_max_files"])
                c.log_max_files = g["log_max_files"].as<size_t>();
            if (g["data_dir"])
                c.data_dir = g["data_dir"].as<std::string>();
            if (auto dirs = g["pipeline_dirs"]) {
                if (!dirs.IsSequence())
                    return Invalid("pipeline_dirs must be a sequence");
                for (const auto& d : dirs)
                    c.pipeline_dirs.push_back(d.as<std::string>());
            }
        }
        if (!std::set<std::string>{"trace", "debug", "info", "warn", "error"}
                 .count(c.log_level))
            return Invalid("invalid log_level");
        if (auto e = root["engine"]) {
            Keys(e,
                 {"process_pool_threads", "sink_pool_threads",
                  "event_loop_threads", "management_threads",
                  "max_pipeline_instances", "managed_memory_bytes",
                  "process_max_queue_items", "sink_max_queue_items",
                  "process_max_in_flight", "sink_max_in_flight", "channel"},
                 "engine");
#define IL_READ_ENGINE(field) \
    if (e[#field])            \
        c.engine.field = e[#field].as<decltype(c.engine.field)>();
            IL_READ_ENGINE(process_pool_threads)
            IL_READ_ENGINE(sink_pool_threads)
            IL_READ_ENGINE(event_loop_threads)
            IL_READ_ENGINE(management_threads)
            IL_READ_ENGINE(max_pipeline_instances)
            IL_READ_ENGINE(managed_memory_bytes)
            IL_READ_ENGINE(process_max_queue_items)
            IL_READ_ENGINE(sink_max_queue_items)
            IL_READ_ENGINE(process_max_in_flight)
            IL_READ_ENGINE(sink_max_in_flight)
#undef IL_READ_ENGINE
            if (auto q = e["channel"]) {
                Keys(q,
                     {"size", "drop_policy", "backpressure_high",
                      "backpressure_low"},
                     "channel");
                if (q["size"])
                    c.engine.channel.size = q["size"].as<std::string>();
                if (q["drop_policy"])
                    c.engine.channel.drop_policy =
                        q["drop_policy"].as<std::string>();
                if (q["backpressure_high"])
                    c.engine.channel.backpressure_high =
                        q["backpressure_high"].as<double>();
                if (q["backpressure_low"])
                    c.engine.channel.backpressure_low =
                        q["backpressure_low"].as<double>();
            }
        }
        auto engine_status = ValidateEngineConfig(c.engine);
        if (!engine_status.ok())
            return engine_status;
        if (auto pipelines = root["pipelines"]) {
            if (!pipelines.IsSequence())
                return Invalid("pipelines must be a sequence");
            std::unordered_set<std::string> ids;
            for (const auto& m : pipelines) {
                Keys(m,
                     {"id", "type", "config", "desired_state",
                      "config_revision", "outputs"},
                     "pipeline");
                PipelineSpec spec;
                spec.id = Required(m, "id");
                spec.type = Required(m, "type");
                if (!ids.insert(spec.id).second)
                    return Invalid("duplicate pipeline id");
                if (m["config"] && !m["config"].IsMap())
                    return Invalid("pipeline config must be a map");
                Flatten(m["config"], "", &spec.config);
                if (m["desired_state"])
                    spec.desired_state = m["desired_state"].as<std::string>();
                if (spec.desired_state != "running" &&
                    spec.desired_state != "paused" &&
                    spec.desired_state != "stopped")
                    return Invalid("invalid desired_state");
                if (m["config_revision"])
                    spec.config_revision = m["config_revision"].as<uint32_t>();
                if (!spec.config_revision)
                    return Invalid("config_revision must be positive");
                auto outputs = m["outputs"];
                if (!outputs || !outputs.IsSequence() || !outputs.size())
                    return Invalid("pipeline requires outputs");
                std::unordered_set<std::string> names;
                for (const auto& o : outputs) {
                    Keys(o, {"id", "type", "config"}, "output");
                    OutputSpec output;
                    output.id = Required(o, "id");
                    output.type = Required(o, "type");
                    if (!names.insert(output.id).second)
                        return Invalid("duplicate output id in pipeline");
                    if (o["config"] && !o["config"].IsMap())
                        return Invalid("output config must be a map");
                    Flatten(o["config"], "", &output.config);
                    spec.outputs.push_back(std::move(output));
                }
                c.pipelines.push_back(std::move(spec));
            }
        }
        if (c.engine.max_pipeline_instances &&
            c.pipelines.size() > c.engine.max_pipeline_instances)
            return Invalid("too many pipelines");
        return c;
    }
};
}  // namespace illuminator
