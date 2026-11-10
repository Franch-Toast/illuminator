// 完整业务模块的管理实现。管理队列串行化变更，数据执行只进入共享业务池。
// 全量配置先在局部验证再发布，运行期操作以编号查询终态，慢资源调用在锁外。
#include "modules/infra/module_manager.h"
#include <algorithm>
#include <filesystem>
#include <future>
#include <unordered_set>
#include "core/engine/infrastructure_manager.h"

namespace illuminator {
namespace {
Status Invalid(const std::string& msg) {
    return Status::Error(StatusCode::kInvalidArgument, msg);
}
Status Invoke(const std::function<Status()>& fn) {
    try {
        return fn();
    } catch (const std::exception& e) {
        return Status::Error(StatusCode::kInternal, e.what());
    } catch (...) {
        return Status::Error(StatusCode::kInternal,
                             "management operation threw");
    }
}
}  // namespace
ModuleManager::ModuleManager() {
    // 先构造共享基础设施，确保进程退出时管理器先销毁并排空业务。
    (void)InfrastructureManager::Instance();
    ThreadPool::Options o;
    o.threads = 1;
    o.name_prefix = "management";
    o.max_queue_items = 256;
    management_ = std::make_unique<ThreadPool>(o);
}
ModuleManager::~ModuleManager() {
    Sync([this] { return StopAll(); });
    management_->DrainAndStop();
}
// 同步宿主操作仍通过管理队列执行，保持与异步模块操作的全局顺序。
Status ModuleManager::Sync(std::function<Status()> operation) {
    auto promise = std::make_shared<std::promise<Status>>();
    auto future = promise->get_future();
    auto submitted =
        management_->TrySubmit([promise, operation = std::move(operation)] {
            promise->set_value(Invoke(operation));
        });
    if (submitted != ThreadPool::SubmitResult::kAccepted)
        return Status::Error(StatusCode::kUnavailable,
                             "management queue unavailable");
    return future.get();
}
Status ModuleManager::LoadModulesFromDirs(
    const std::vector<std::string>& dirs) {
    return Sync([this, dirs] {
        so_loader_.SetAllowedDirs(dirs);
        size_t before = so_loader_.Descriptors().size();
        for (const auto& dir : dirs) {
            std::error_code ec;
            if (!std::filesystem::exists(dir, ec))
                continue;
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                if (entry.path().extension() != ".so")
                    continue;
                auto status = so_loader_.LoadModule(entry.path().string());
                if (!status.ok())
                    return status;
            }
        }
        const auto& descriptors = so_loader_.Descriptors();
        for (size_t i = before; i < descriptors.size(); ++i) {
            const auto* desc = descriptors[i];
            auto library = so_loader_.Library(i);
            ModuleRegistry::Instance().Register(desc->name, [desc, library] {
                auto* raw = static_cast<Workflow*>(desc->create());
                return std::shared_ptr<Workflow>(
                    raw, [desc, library](Workflow* p) { desc->destroy(p); });
            });
        }
        return Status::Ok();
    });
}
void ModuleManager::PrintRegisteredModules() const {
    for (const auto& name : ModuleRegistry::Instance().List())
        IL_INFO("Module: {}", name);
}
Status ModuleManager::ApplyConfig(const RuntimeConfig& config) {
    return Sync([this, config] { return Build(config); });
}
Status ModuleManager::Start() {
    return Sync([this] { return StartAll(); });
}
Status ModuleManager::Stop() {
    return Sync([this] { return StopAll(); });
}
bool ModuleManager::IsRunning() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}
bool ModuleManager::HasAppliedConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !instances_.empty();
}
// 先在局部构造全部资源，完整校验后再发布；失败不替换上一份有效配置。
Status ModuleManager::Build(const RuntimeConfig& config) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_)
            return Status::Error(StatusCode::kConflict,
                                 "stop before replacing configuration");
    }
    if (config.api_version != 3)
        return Invalid("api_version must be 3; use modules/outputs");
    auto engine_status = ValidateEngineConfig(config.engine);
    if (!engine_status.ok())
        return engine_status;
    if (config.engine.max_module_instances &&
        config.modules.size() > config.engine.max_module_instances)
        return Status::Error(StatusCode::kResourceExhausted,
                             "too many modules");
    std::unordered_map<std::string, ManagedInstance> instances;
    std::unordered_set<Workflow*> workflows;
    std::unordered_set<Output*> outputs;
    std::vector<std::shared_ptr<Pipeline>> pipelines;
    for (const auto& spec : config.modules) {
        if (spec.id.empty() || spec.type.empty() || instances.count(spec.id) ||
            !spec.config_revision || spec.outputs.empty())
            return Invalid(
                "module requires unique id, type, positive revision and "
                "outputs");
        if (spec.desired_state != "running" && spec.desired_state != "paused" &&
            spec.desired_state != "stopped")
            return Invalid("invalid desired_state");
        auto workflow = ModuleRegistry::Instance().Create(spec.type);
        if (!workflow)
            return Status::Error(StatusCode::kNotFound,
                                 "unknown module type " + spec.type);
        if (!workflows.insert(workflow.get()).second)
            return Invalid(
                "module factories must create independent workflows");
        auto st = Invoke([&] {
            return workflow->init ? workflow->init(spec.config) : Status::Ok();
        });
        if (!st.ok())
            return st;
        ManagedInstance instance;
        instance.spec = spec;
        instance.workflow = workflow;
        instance.pipeline = std::make_shared<Pipeline>(
            spec.id, ResolveChannelCapacity(config.engine.channel.size),
            ResolveDropPolicy(config.engine.channel.drop_policy),
            config.engine.channel.backpressure_high,
            config.engine.channel.backpressure_low);
        st = instance.pipeline->BindWorkflow(spec.id, workflow,
                                             spec.config_revision);
        if (!st.ok())
            return st;
        std::unordered_set<std::string> names;
        for (const auto& out : spec.outputs) {
            if (out.id.empty() || !names.insert(out.id).second)
                return Invalid("duplicate or empty output id");
            auto output = OutputRegistry::Instance().Create(out.type);
            if (!output)
                return Status::Error(StatusCode::kNotFound,
                                     "unknown output type " + out.type);
            if (!outputs.insert(output.get()).second)
                return Invalid(
                    "output factories must create independent resources");
            st = Invoke([&] { return output->Init(out.config); });
            if (st.ok())
                st = instance.pipeline->AddSink(out.id, output);
            if (!st.ok())
                return st;
            instance.outputs.push_back(std::move(output));
        }
        auto& snap = instance.snapshot;
        snap.id = spec.id;
        snap.type = spec.type;
        snap.description = workflow->description;
        snap.desired_state = spec.desired_state;
        snap.applied_state = "stopped";
        snap.applied_revision = snap.desired_revision = spec.config_revision;
        pipelines.push_back(instance.pipeline);
        instances.emplace(spec.id, std::move(instance));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        instances_.swap(instances);
        pipelines_.swap(pipelines);
        engine_ = config.engine;
    }
    return Status::Ok();
}
// 宿主先启用共享设施，再按每个模块的期望状态启动。失败时回滚已启用资源。
Status ModuleManager::StartAll() {
    EngineConfig engine;
    std::vector<std::shared_ptr<Pipeline>> pipelines;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_)
            return Status::Error(StatusCode::kAlreadyExists,
                                 "manager already running");
        engine = engine_;
        pipelines = pipelines_;
    }
    if (pipelines.empty())
        return Invalid("no configured pipelines");
    auto& infra = InfrastructureManager::Instance();
    auto status = infra.Start(engine);
    if (!status.ok())
        return status;
    for (auto& pipeline : pipelines) {
        pipeline->SetProcessPool(infra.GetProcessPool());
        pipeline->SetSinkPool(infra.GetSinkPool());
        pipeline->SetEventLoop(infra.GetEventLoop());
        std::string desired;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& item : instances_)
                if (item.second.pipeline == pipeline) {
                    desired = item.second.snapshot.desired_state;
                    break;
                }
        }
        if (desired == "stopped")
            continue;
        status = pipeline->Start();
        if (status.ok() && desired == "paused")
            status = pipeline->Pause();
        if (!status.ok()) {
            bool drained = true;
            for (auto& old : pipelines)
                if (!old->Stop().ok())
                    drained = false;
            if (drained)
                infra.Stop();
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = !drained;
            for (auto& item : instances_) {
                item.second.snapshot.applied_state =
                    drained ? "stopped" : "failed";
                item.second.snapshot.last_error = status.message();
            }
            return status;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& item : instances_)
            if (item.second.pipeline == pipeline)
                item.second.snapshot.applied_state = desired;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = true;
    return Status::Ok();
}
// 先逐模块排空再停共享池；任何模块超时/清理失败都不能提前释放基础设施。
Status ModuleManager::StopAll() {
    std::vector<std::shared_ptr<Pipeline>> pipelines;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_)
            return Status::Ok();
        pipelines = pipelines_;
    }
    Status result;
    for (auto it = pipelines.rbegin(); it != pipelines.rend(); ++it) {
        auto status = (*it)->Stop();
        if (!status.ok())
            result = status;
        std::unordered_map<std::string,
                           std::unordered_map<std::string, std::string>>
            info;
        if (status.ok()) {
            for (const auto& item : instances_)
                if (item.second.pipeline == *it) {
                    auto& values = info[item.first];
                    if (item.second.workflow->resource_info)
                        values = item.second.workflow->resource_info();
                    for (size_t i = 0; i < item.second.outputs.size(); ++i)
                        for (const auto& value :
                             item.second.outputs[i]->ResourceInfo())
                            values[item.second.spec.outputs[i].id + "." +
                                   value.first] = value.second;
                }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& item : instances_)
            if (item.second.pipeline == *it) {
                if (status.ok())
                    item.second.snapshot.resource_info = info[item.first];
                item.second.snapshot.applied_state =
                    status.ok() ? "stopped" : "stopping";
                if (!status.ok())
                    item.second.snapshot.last_error = status.message();
            }
    }
    if (!result.ok())
        return result;  // 池与业务资源保留，后续 Stop 可安全重试。
    result = InfrastructureManager::Instance().Stop();
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    return result;
}
StatusOr<uint64_t> ModuleManager::StartModule(const std::string& id) {
    return Request("start", id);
}
StatusOr<uint64_t> ModuleManager::StopModule(const std::string& id) {
    return Request("stop", id);
}
StatusOr<uint64_t> ModuleManager::Pause(const std::string& id) {
    return Request("pause", id);
}
StatusOr<uint64_t> ModuleManager::Resume(const std::string& id) {
    return Request("resume", id);
}
StatusOr<uint64_t> ModuleManager::RemoveModule(const std::string& id) {
    return Request("remove", id);
}
StatusOr<uint64_t> ModuleManager::Reconfigure(const std::string& id,
                                              const ConfigValue& c,
                                              uint32_t revision) {
    return Request("reconfigure", id, c, revision);
}
// 先校验请求并返回 operation id；管理 worker 取任务后仍须二次校验版本。
StatusOr<uint64_t> ModuleManager::Request(const std::string& kind,
                                          const std::string& id,
                                          ConfigValue config,
                                          uint32_t expected) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = instances_.find(id);
    if (it == instances_.end())
        return Status::Error(StatusCode::kNotFound, "unknown instance " + id);
    if ((kind == "start" || kind == "resume") && !running_)
        return Status::Error(StatusCode::kConflict, "start the host first");
    if (kind == "reconfigure" && expected &&
        expected != it->second.snapshot.applied_revision)
        return Status::Error(StatusCode::kConflict,
                             "stale configuration revision");
    const uint64_t operation = next_operation_++;
    OperationResult result;
    result.id = operation;
    result.kind = kind;
    result.instance = id;
    operations_[operation] = result;
    auto admitted = management_->TrySubmit(
        [this, operation, kind, id, config = std::move(config), expected] {
            Operate(operation, kind, id, config, expected);
        });
    if (admitted != ThreadPool::SubmitResult::kAccepted) {
        operations_.erase(operation);
        return Status::Error(StatusCode::kResourceExhausted,
                             "management queue full");
    }
    return operation;
}
// 不持 mutex_ 调用业务或等待 Pipeline，避免慢生命周期方法阻塞状态读取。
void ModuleManager::Operate(uint64_t operation, std::string kind,
                            std::string id, ConfigValue config,
                            uint32_t expected) {
    ManagedInstance instance;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        operations_[operation].state = "running";
        auto it = instances_.find(id);
        if (it == instances_.end()) {
            auto& op = operations_[operation];
            op.status =
                Status::Error(StatusCode::kNotFound, "instance removed");
            op.state = "failed";
            return;
        }
        instance = it->second;
        if (kind == "reconfigure" && expected &&
            expected != instance.snapshot.applied_revision) {
            auto& op = operations_[operation];
            op.status = Status::Error(StatusCode::kConflict,
                                      "stale configuration revision");
            op.state = "failed";
            return;
        }
        if (kind == "pause" || kind == "resume")
            for (auto& entry : instances_)
                if (entry.second.pipeline == instance.pipeline)
                    entry.second.snapshot.desired_state =
                        kind == "pause" ? "paused" : "running";
        if (kind == "reconfigure")
            it->second.snapshot.desired_revision =
                instance.snapshot.applied_revision + 1;
    }
    bool configured = false, removed = false;
    auto status = Invoke([&]() -> Status {
        if (kind == "pause")
            return instance.pipeline->Pause();
        if (kind == "resume")
            return instance.pipeline->Resume();
        if (kind == "start")
            return instance.pipeline->Start();
        if (kind == "stop" || kind == "remove") {
            auto st = instance.pipeline->Stop();
            removed = st.ok() && kind == "remove";
            return st;
        }
        const bool resume = instance.pipeline->IsRunning();
        auto st = resume ? instance.pipeline->Pause() : Status::Ok();
        if (!st.ok())
            return st;
        st = instance.pipeline->Reconfigure(id, config);
        configured = st.ok();
        if (resume) {
            auto resumed = instance.pipeline->Resume();
            if (st.ok())
                st = resumed;
        }
        return st;
    });
    std::lock_guard<std::mutex> lock(mutex_);
    auto& op = operations_[operation];
    op.status = status;
    op.state = status.ok() ? "succeeded" : "failed";
    auto it = instances_.find(id);
    if (it == instances_.end())
        return;
    if (configured) {
        it->second.spec.config = config;
        ++it->second.snapshot.applied_revision;
        it->second.spec.config_revision = it->second.snapshot.applied_revision;
    }
    op.revision = it->second.snapshot.applied_revision;
    if (removed) {
        auto pipeline = instance.pipeline;
        instances_.erase(it);
        pipelines_.erase(
            std::remove(pipelines_.begin(), pipelines_.end(), pipeline),
            pipelines_.end());
        return;
    }
    if (!status.ok()) {
        it->second.snapshot.last_error = status.message();
        return;
    }
    if (kind == "start" || kind == "stop") {
        it->second.snapshot.applied_state = it->second.snapshot.desired_state =
            kind == "start" ? "running" : "stopped";
    }
    if (kind == "pause" || kind == "resume") {
        for (auto& item : instances_)
            if (item.second.pipeline == instance.pipeline)
                item.second.snapshot.applied_state =
                    kind == "pause" ? "paused" : "running";
    }
    it->second.snapshot.last_error.clear();
    op.revision = it->second.snapshot.applied_revision;
}
StatusOr<OperationResult> ModuleManager::GetOperation(uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = operations_.find(id);
    if (it == operations_.end())
        return Status::Error(StatusCode::kNotFound, "unknown operation");
    return it->second;
}
// 只复制缓存与 Pipeline 快照，不执行 ResourceInfo 或用户回调。
StatusOr<ModuleSnapshot> ModuleManager::GetSnapshot(
    const std::string& id) const {
    ModuleSnapshot snapshot;
    std::shared_ptr<Pipeline> pipeline;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = instances_.find(id);
        if (it == instances_.end())
            return Status::Error(StatusCode::kNotFound,
                                 "unknown instance " + id);
        snapshot = it->second.snapshot;
        pipeline = it->second.pipeline;
    }
    snapshot.runtime = pipeline->GetSnapshot();
    if (snapshot.runtime.lifecycle == "failed" ||
        snapshot.runtime.lifecycle == "stopping" ||
        snapshot.runtime.lifecycle == "pausing" ||
        snapshot.runtime.lifecycle == "paused")
        snapshot.applied_state = snapshot.runtime.lifecycle;
    if (!snapshot.runtime.last_error.empty())
        snapshot.last_error = snapshot.runtime.last_error;
    return snapshot;
}
}  // namespace illuminator
