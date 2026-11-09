// ============================================================================
// PluginManager 实现 — 配置构建、生命周期与实例操作
// ============================================================================

#include "plugin/infra/plugin_manager.h"

#include <algorithm>
#include <utility>

#include "core/engine/infrastructure_manager.h"
#include "core/engine/pipeline.h"
#include "plugin/api/aggregator_plugin.h"
#include "plugin/api/processor_plugin.h"
#include "plugin/api/sink_plugin.h"
#include "plugin/api/source_plugin.h"

namespace illuminator {
namespace {

constexpr uint32_t kSupportedApiVersion = 1;

std::shared_ptr<Plugin> CreatePluginByRole(const PluginInstanceSpec& spec,
                                           const std::string& role,
                                           Status* error) {
    PluginRegistry& registry = PluginRegistry::Instance();
    if (role == "source") {
        auto plugin = registry.CreateSource(spec.type);
        if (!plugin) {
            *error = Status::Error(StatusCode::kNotFound,
                                   "unknown source plugin type '" +
                                       spec.type + "'");
            return nullptr;
        }
        return plugin;
    }
    if (role == "processor") {
        auto plugin = registry.CreateProcessor(spec.type);
        if (!plugin) {
            *error = Status::Error(StatusCode::kNotFound,
                                   "unknown processor plugin type '" +
                                       spec.type + "'");
            return nullptr;
        }
        return plugin;
    }
    if (role == "aggregator") {
        auto plugin = registry.CreateAggregator(spec.type);
        if (!plugin) {
            *error = Status::Error(StatusCode::kNotFound,
                                   "unknown aggregator plugin type '" +
                                       spec.type + "'");
            return nullptr;
        }
        return plugin;
    }
    if (role == "sink") {
        auto plugin = registry.CreateSink(spec.type);
        if (!plugin) {
            *error = Status::Error(StatusCode::kNotFound,
                                   "unknown sink plugin type '" + spec.type +
                                       "'");
            return nullptr;
        }
        return plugin;
    }
    *error = Status::Error(StatusCode::kInternal,
                           "invalid plugin role '" + role + "'");
    return nullptr;
}

}  // namespace

PluginManager::PluginManager() = default;

PluginManager::~PluginManager() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        // 静态析构顺序无法保证 InfrastructureManager 仍然存活（其定时器
        // 指针由 Pipeline 保存）。进程退出路径上泄漏 Pipeline，避免在
        // 析构阶段访问已销毁的 TimerWheel；正常路径必须显式 Stop()。
        for (auto& pipeline : pipelines_) pipeline.release();
        pipelines_.clear();
        running_ = false;
    }
}

// ============================================================================
// 动态库插件加载
// ============================================================================
Status PluginManager::LoadPluginsFromDirs(const std::vector<std::string>& dirs) {
    if (dirs.empty()) return Status::Ok();
    so_loader_.SetAllowedDirs(dirs);

    size_t before_count = so_loader_.Descriptors().size();
    for (auto& dir : dirs) {
        if (!std::filesystem::exists(dir)) {
            IL_WARN("Plugin directory does not exist: {}", dir);
            continue;
        }
        for (auto& entry : std::filesystem::directory_iterator(dir)) {
            if (entry.path().extension() == ".so") {
                auto status = so_loader_.LoadPlugin(entry.path().string());
                if (!status.ok()) {
                    IL_ERROR("Failed to load plugin {}: {}",
                             entry.path().string(), status.message());
                }
            }
        }
    }

    auto& reg = PluginRegistry::Instance();
    auto& descriptors = so_loader_.Descriptors();
    for (size_t i = before_count; i < descriptors.size(); ++i) {
        const IlPluginDescriptor* desc = descriptors[i];
        if (!desc || !desc->create || !desc->name) continue;
        auto plugin_type = static_cast<PluginType>(desc->type);
        std::string name(desc->name);
        switch (plugin_type) {
            case PluginType::kSource:
                reg.RegisterSource(name, [desc]() {
                    void* raw = desc->create(nullptr);
                    return std::unique_ptr<SourcePlugin>(
                        static_cast<SourcePlugin*>(raw));
                });
                break;
            case PluginType::kProcessor:
                reg.RegisterProcessor(name, [desc]() {
                    void* raw = desc->create(nullptr);
                    return std::unique_ptr<ProcessorPlugin>(
                        static_cast<ProcessorPlugin*>(raw));
                });
                break;
            case PluginType::kAggregator:
                reg.RegisterAggregator(name, [desc]() {
                    void* raw = desc->create(nullptr);
                    return std::unique_ptr<AggregatorPlugin>(
                        static_cast<AggregatorPlugin*>(raw));
                });
                break;
            case PluginType::kSink:
                reg.RegisterSink(name, [desc]() {
                    void* raw = desc->create(nullptr);
                    return std::unique_ptr<SinkPlugin>(
                        static_cast<SinkPlugin*>(raw));
                });
                break;
        }
        IL_INFO("Bridged SO plugin '{}' -> PluginRegistry (type={})",
                name, PluginTypeToString(plugin_type));
    }
    return Status::Ok();
}

void PluginManager::PrintRegisteredPlugins() const {
    auto& reg = PluginRegistry::Instance();
    IL_INFO("=== Registered Plugins ===");
    for (auto& n : reg.ListSources()) IL_INFO("  Source:     {}", n);
    for (auto& n : reg.ListProcessors()) IL_INFO("  Processor:  {}", n);
    for (auto& n : reg.ListAggregators()) IL_INFO("  Aggregator: {}", n);
    for (auto& n : reg.ListSinks()) IL_INFO("  Sink:       {}", n);
}

// ============================================================================
// 配置构建
// ============================================================================
Status PluginManager::ApplyConfig(const RuntimeConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return Status::Error(StatusCode::kConflict,
                             "cannot apply config while running; stop first");
    }
    Status status = BuildLocked(config);
    RecordOperationLocked("apply_config", "", status);
    return status;
}

Status PluginManager::BuildLocked(const RuntimeConfig& config) {
    if (config.api_version != kSupportedApiVersion) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "unsupported api_version " +
                                 std::to_string(config.api_version));
    }
    if (config.engine.max_plugin_instances > 0 &&
        config.plugins.size() > config.engine.max_plugin_instances) {
        return Status::Error(
            StatusCode::kResourceExhausted,
            "plugin instance count exceeds max_plugin_instances");
    }

    // 从 pipeline 声明推导每个实例的角色；一个实例只能出现在一个位置。
    std::unordered_map<std::string, std::string> role_of;
    std::unordered_map<std::string, std::string> pipeline_of;
    auto assign_role = [&](const std::string& id, const char* role,
                           const std::string& pipeline) -> Status {
        if (role_of.count(id) != 0) {
            return Status::Error(
                StatusCode::kConflict,
                "plugin '" + id +
                    "' is referenced more than once in pipelines");
        }
        role_of[id] = role;
        pipeline_of[id] = pipeline;
        return Status::Ok();
    };

    for (const auto& spec : config.pipelines) {
        if (spec.name.empty() || spec.source.empty() || spec.sinks.empty()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "pipeline requires name, source and sinks");
        }
        Status status = assign_role(spec.source, "source", spec.name);
        if (!status.ok()) return status;
        for (const auto& id : spec.processors) {
            status = assign_role(id, "processor", spec.name);
            if (!status.ok()) return status;
        }
        if (!spec.aggregator.empty()) {
            status = assign_role(spec.aggregator, "aggregator", spec.name);
            if (!status.ok()) return status;
        }
        for (const auto& id : spec.sinks) {
            status = assign_role(id, "sink", spec.name);
            if (!status.ok()) return status;
        }
    }

    std::unordered_map<std::string, const PluginInstanceSpec*> spec_by_id;
    for (const auto& spec : config.plugins) {
        if (spec.id.empty() || spec.type.empty()) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "plugin instance requires id and type");
        }
        if (!spec_by_id.emplace(spec.id, &spec).second) {
            return Status::Error(StatusCode::kAlreadyExists,
                                 "duplicate plugin id '" + spec.id + "'");
        }
        if (spec.run_mode == "process") {
            return Status::Error(StatusCode::kUnimplemented,
                                 "process run_mode is not supported");
        }
        if (spec.run_mode != "shared" && spec.run_mode != "dedicated") {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "plugin '" + spec.id +
                                     "' has invalid run_mode");
        }
        if (spec.run_mode == "dedicated") {
            return Status::Error(
                StatusCode::kUnimplemented,
                "dedicated run_mode is not implemented; use shared");
        }
    }
    // 先确认 pipeline 引用的实例都存在，再检查未被引用的实例，
    // 让“引用不存在”的配置得到最直接的 kNotFound。
    for (const auto& [id, role] : role_of) {
        (void)role;
        if (spec_by_id.count(id) == 0) {
            return Status::Error(StatusCode::kNotFound,
                                 "pipeline references unknown plugin '" + id +
                                     "'");
        }
    }
    for (const auto& spec : config.plugins) {
        if (role_of.count(spec.id) == 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "plugin '" + spec.id +
                                     "' is not referenced by any pipeline");
        }
    }

    std::vector<ManagedInstance> instances;
    instances.reserve(config.plugins.size());
    std::unordered_map<std::string, size_t> index_of;
    for (const auto& spec : config.plugins) {
        const std::string& role = role_of.at(spec.id);
        Status create_error;
        std::shared_ptr<Plugin> plugin =
            CreatePluginByRole(spec, role, &create_error);
        if (!plugin) return create_error;

        Status init = plugin->Init(spec.config);
        if (!init.ok()) {
            return Status::Wrap(
                init, "init plugin '" + spec.id + "' (" + spec.type + ")");
        }
        Status support = plugin->CheckSupport();
        if (!support.ok()) {
            return Status::Wrap(support, "plugin '" + spec.id +
                                             "' is unavailable");
        }

        ManagedInstance instance;
        instance.spec = spec;
        instance.plugin = std::move(plugin);
        instance.role = role;
        instance.pipeline = pipeline_of.at(spec.id);
        instance.applied_revision = spec.config_revision;
        instances.push_back(std::move(instance));
        index_of[spec.id] = instances.size() - 1;
    }

    // 组装 Pipeline。shared_ptr 同时被 Manager 与 Pipeline 持有。
    std::vector<std::unique_ptr<Pipeline>> pipelines;
    const auto& channel = config.engine.channel;
    for (const auto& spec : config.pipelines) {
        auto pipeline = std::make_unique<Pipeline>(
            spec.name, ResolveChannelCapacity(channel.size),
            ResolveDropPolicy(channel.drop_policy), channel.backpressure_high,
            channel.backpressure_low);
        pipeline->SetAutoCollect(true);

        auto& source_instance = instances[index_of.at(spec.source)];
        auto source =
            std::dynamic_pointer_cast<SourcePlugin>(source_instance.plugin);
        if (!source) {
            return Status::Error(StatusCode::kInternal,
                                 "source instance has wrong plugin type");
        }
        pipeline->SetSourceShared(std::move(source));

        for (const auto& id : spec.processors) {
            auto& instance = instances[index_of.at(id)];
            auto processor = std::dynamic_pointer_cast<ProcessorPlugin>(
                instance.plugin);
            if (!processor) {
                return Status::Error(StatusCode::kInternal,
                                     "processor instance has wrong type");
            }
            pipeline->AddProcessorShared(std::move(processor));
        }
        if (!spec.aggregator.empty()) {
            auto& instance = instances[index_of.at(spec.aggregator)];
            auto aggregator = std::dynamic_pointer_cast<AggregatorPlugin>(
                instance.plugin);
            if (!aggregator) {
                return Status::Error(StatusCode::kInternal,
                                     "aggregator instance has wrong type");
            }
            pipeline->SetAggregatorShared(std::move(aggregator));
        }
        for (const auto& id : spec.sinks) {
            auto& instance = instances[index_of.at(id)];
            auto sink =
                std::dynamic_pointer_cast<SinkPlugin>(instance.plugin);
            if (!sink) {
                return Status::Error(StatusCode::kInternal,
                                     "sink instance has wrong type");
            }
            pipeline->AddSinkShared(std::move(sink));
        }
        pipelines.push_back(std::move(pipeline));
    }

    // 全部成功后才替换旧配置，失败时保留原状态。
    ClearLocked();
    engine_ = config.engine;
    instances_ = std::move(instances);
    pipelines_ = std::move(pipelines);
    // 空配置表示“已复位到未配置状态”，供管理面清理旧配置。
    applied_ = !instances_.empty() || !pipelines_.empty();
    return Status::Ok();
}

void PluginManager::ClearLocked() {
    // 调用前必须已 Stop；Pipeline 析构会再次 Stop（幂等）。
    pipelines_.clear();
    instances_.clear();
    applied_ = false;
}

// ============================================================================
// 生命周期
// ============================================================================
Status PluginManager::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return Status::Ok();
    if (!applied_) {
        Status status = Status::Error(StatusCode::kConflict,
                                      "no configuration applied");
        RecordOperationLocked("start", "", status);
        return status;
    }

    auto& infrastructure = InfrastructureManager::Instance();
    Status status = infrastructure.Start(engine_);
    if (!status.ok()) {
        RecordOperationLocked("start", "", status);
        return status;
    }

    size_t started = 0;
    for (auto& pipeline : pipelines_) {
        pipeline->SetCollectPool(infrastructure.GetCollectPool());
        pipeline->SetProcessPool(infrastructure.GetProcessPool());
        pipeline->SetSinkPool(infrastructure.GetSinkPool());
        pipeline->SetTimerWheel(&infrastructure.GetTimerWheel());
        status = pipeline->Start();
        if (!status.ok()) {
            for (size_t i = started; i > 0; --i) {
                pipelines_[i - 1]->Stop();
            }
            infrastructure.Stop();
            RecordOperationLocked("start", "", status);
            return status;
        }
        ++started;
    }

    running_ = true;
    for (auto& instance : instances_) {
        instance.applied_state = "running";
        instance.last_error.clear();
    }
    Status desired = ApplyDesiredStateLocked();
    RecordOperationLocked("start", "", desired);
    return desired;
}

Status PluginManager::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return Status::Ok();
    for (size_t i = pipelines_.size(); i > 0; --i) {
        pipelines_[i - 1]->Stop();
    }
    InfrastructureManager::Instance().Stop();
    running_ = false;
    for (auto& instance : instances_) instance.applied_state = "stopped";
    Status status = Status::Ok();
    RecordOperationLocked("stop", "", status);
    return status;
}

bool PluginManager::IsRunning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

bool PluginManager::HasAppliedConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return applied_;
}

Status PluginManager::ApplyDesiredStateLocked() {
    Status overall = Status::Ok();
    for (auto& instance : instances_) {
        if (instance.spec.desired_state == "running") continue;
        Pipeline* pipeline = FindPipelineLocked(instance.pipeline);
        if (!pipeline) continue;
        Status status = pipeline->PausePlugin(instance.plugin->Name());
        if (!status.ok() && overall.ok()) overall = status;
        if (status.ok()) {
            instance.applied_state =
                instance.spec.desired_state == "stopped" ? "stopped" : "paused";
        } else {
            instance.last_error = status.message();
        }
    }
    return overall;
}

// ============================================================================
// 实例操作
// ============================================================================
PluginManager::ManagedInstance* PluginManager::FindInstanceLocked(
    const std::string& id) {
    for (auto& instance : instances_) {
        if (instance.spec.id == id) return &instance;
    }
    return nullptr;
}

const PluginManager::ManagedInstance* PluginManager::FindInstanceLocked(
    const std::string& id) const {
    for (const auto& instance : instances_) {
        if (instance.spec.id == id) return &instance;
    }
    return nullptr;
}

Pipeline* PluginManager::FindPipelineLocked(const std::string& name) {
    for (auto& pipeline : pipelines_) {
        if (pipeline->name() == name) return pipeline.get();
    }
    return nullptr;
}

StatusOr<uint64_t> PluginManager::Pause(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ManagedInstance* instance = FindInstanceLocked(id);
    if (!instance) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "unknown plugin instance '" + id + "'");
        return status;
    }
    if (!running_) {
        Status status = Status::Error(StatusCode::kConflict,
                                      "manager is not running");
        RecordOperationLocked("pause", id, status);
        return status;
    }
    Pipeline* pipeline = FindPipelineLocked(instance->pipeline);
    if (!pipeline) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "pipeline not found for '" + id + "'");
        RecordOperationLocked("pause", id, status);
        return status;
    }
    Status status = pipeline->PausePlugin(instance->plugin->Name());
    if (status.ok()) {
        instance->applied_state = "paused";
        instance->last_error.clear();
    } else {
        instance->last_error = status.message();
    }
    return RecordOperationLocked("pause", id, status);
}

StatusOr<uint64_t> PluginManager::Resume(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ManagedInstance* instance = FindInstanceLocked(id);
    if (!instance) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "unknown plugin instance '" + id + "'");
        return status;
    }
    if (!running_) {
        Status status = Status::Error(StatusCode::kConflict,
                                      "manager is not running");
        RecordOperationLocked("resume", id, status);
        return status;
    }
    Pipeline* pipeline = FindPipelineLocked(instance->pipeline);
    if (!pipeline) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "pipeline not found for '" + id + "'");
        RecordOperationLocked("resume", id, status);
        return status;
    }
    Status status = pipeline->ResumePlugin(instance->plugin->Name());
    if (status.ok()) {
        instance->applied_state = "running";
        instance->last_error.clear();
    } else {
        instance->last_error = status.message();
    }
    return RecordOperationLocked("resume", id, status);
}

StatusOr<uint64_t> PluginManager::Reconfigure(const std::string& id,
                                              const ConfigValue& config,
                                              uint32_t expected_revision) {
    std::lock_guard<std::mutex> lock(mutex_);
    ManagedInstance* instance = FindInstanceLocked(id);
    if (!instance) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "unknown plugin instance '" + id + "'");
        return status;
    }
    if (expected_revision != 0 &&
        expected_revision != instance->applied_revision) {
        Status status = Status::Error(
            StatusCode::kConflict,
            "stale config revision for '" + id + "': expected " +
                std::to_string(expected_revision) + ", applied " +
                std::to_string(instance->applied_revision));
        RecordOperationLocked("reconfigure", id, status);
        return status;
    }

    Pipeline* pipeline =
        running_ ? FindPipelineLocked(instance->pipeline) : nullptr;
    bool paused = false;
    if (pipeline) {
        Status pause = pipeline->PausePlugin(instance->plugin->Name());
        if (!pause.ok()) {
            RecordOperationLocked("reconfigure", id, pause);
            return pause;
        }
        paused = true;
    }

    Status status = instance->plugin->Reconfigure(config);
    if (paused) {
        Status resume = pipeline->ResumePlugin(instance->plugin->Name());
        if (status.ok() && !resume.ok()) status = resume;
    }

    uint32_t revision = instance->applied_revision;
    if (status.ok()) {
        instance->spec.config = config;
        instance->applied_revision += 1;
        instance->spec.config_revision = instance->applied_revision;
        instance->last_error.clear();
        revision = instance->applied_revision;
    } else {
        instance->last_error = status.message();
    }
    return RecordOperationLocked("reconfigure", id, status, revision);
}

StatusOr<uint64_t> PluginManager::RemoveInstance(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ManagedInstance* instance = FindInstanceLocked(id);
    if (!instance) {
        Status status = Status::Error(StatusCode::kNotFound,
                                      "unknown plugin instance '" + id + "'");
        return status;
    }

    if (running_) {
        if (instance->role != "sink") {
            Status status = Status::Error(
                StatusCode::kConflict,
                "only sinks can be removed while running; stop first");
            RecordOperationLocked("remove_instance", id, status);
            return status;
        }
        Pipeline* pipeline = FindPipelineLocked(instance->pipeline);
        if (!pipeline) {
            Status status = Status::Error(StatusCode::kNotFound,
                                          "pipeline not found for '" + id + "'");
            RecordOperationLocked("remove_instance", id, status);
            return status;
        }
        Status status =
            pipeline->RemoveSinkRuntime(instance->plugin->Name());
        if (!status.ok()) {
            instance->last_error = status.message();
            RecordOperationLocked("remove_instance", id, status);
            return status;
        }
    }

    const std::string plugin_name = instance->plugin->Name();
    for (auto it = instances_.begin(); it != instances_.end(); ++it) {
        if (it->spec.id == id) {
            instances_.erase(it);
            break;
        }
    }
    Status status = Status::Ok();
    IL_INFO("Removed plugin instance '{}' ({})", id, plugin_name);
    return RecordOperationLocked("remove_instance", id, status);
}

// ============================================================================
// 查询与操作记录
// ============================================================================
uint64_t PluginManager::RecordOperationLocked(const std::string& kind,
                                              const std::string& instance,
                                              const Status& status,
                                              uint32_t revision) {
    OperationResult result;
    result.id = next_operation_++;
    result.kind = kind;
    result.instance = instance;
    result.status = status;
    result.revision = revision;
    operations_[result.id] = result;
    return result.id;
}

StatusOr<OperationResult> PluginManager::GetOperation(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = operations_.find(id);
    if (it == operations_.end()) {
        return Status::Error(StatusCode::kNotFound,
                             "unknown operation id " + std::to_string(id));
    }
    return it->second;
}

StatusOr<PluginSnapshot> PluginManager::GetSnapshot(
    const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const ManagedInstance* instance = FindInstanceLocked(id);
    if (!instance) {
        return Status::Error(StatusCode::kNotFound,
                             "unknown plugin instance '" + id + "'");
    }
    PluginSnapshot snapshot;
    snapshot.id = instance->spec.id;
    snapshot.type = instance->spec.type;
    snapshot.role = instance->role;
    snapshot.run_mode = instance->spec.run_mode;
    snapshot.desired_state = instance->spec.desired_state;
    snapshot.applied_state = instance->applied_state;
    snapshot.desired_revision = instance->spec.config_revision;
    snapshot.applied_revision = instance->applied_revision;
    snapshot.last_error = instance->last_error;
    snapshot.pipeline = instance->pipeline;
    return snapshot;
}

}  // namespace illuminator
