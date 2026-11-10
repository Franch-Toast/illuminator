// 模块管理面：串行推进完整模块的配置和生命周期，快照查询只复制缓存。
// 一个 ManagedInstance 拥有一条 Pipeline 和所有业务/输出资源；输出不是
// 可独立管理的业务节点。实例替换须先停止，运行期支持整模块启停/移除。
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/common/config.h"
#include "core/engine/pipeline.h"
#include "core/threading/thread_pool.h"
#include "modules/infra/module_registry.h"
#include "modules/infra/so_loader.h"

namespace illuminator {
struct ModuleSnapshot {
    std::string id, type, description;
    std::string desired_state, applied_state, last_error;
    uint32_t desired_revision = 0, applied_revision = 0;
    std::unordered_map<std::string, std::string> resource_info;
    PipelineSnapshot runtime;
};
struct OperationResult {
    uint64_t id = 0;
    std::string kind, instance, state = "pending";
    Status status;
    uint32_t revision = 0;
};
class ModuleManager {
   public:
    static ModuleManager& Instance() {
        static ModuleManager m;
        return m;
    }
    ModuleManager(const ModuleManager&) = delete;
    ModuleManager& operator=(const ModuleManager&) = delete;
    Status LoadModulesFromDirs(const std::vector<std::string>& dirs);
    ModuleRegistry& Registry() { return ModuleRegistry::Instance(); }
    const SoLoader& Loader() const { return so_loader_; }
    void PrintRegisteredModules() const;
    // 构造完整候选配置后原子发布；仅宿主停止时允许替换。
    Status ApplyConfig(const RuntimeConfig& config);
    Status Start();
    Status Stop();
    bool IsRunning() const;
    bool HasAppliedConfig() const;
    // 以下异步接口返回受理编号，最终成功与否通过 GetOperation 查询。
    StatusOr<uint64_t> StartModule(const std::string& id);
    StatusOr<uint64_t> StopModule(const std::string& id);
    StatusOr<uint64_t> Pause(const std::string& id);
    StatusOr<uint64_t> Resume(const std::string& id);
    StatusOr<uint64_t> Reconfigure(const std::string& id,
                                   const ConfigValue& config,
                                   uint32_t expected_revision);
    StatusOr<uint64_t> RemoveModule(const std::string& id);
    StatusOr<OperationResult> GetOperation(uint64_t id) const;
    StatusOr<ModuleSnapshot> GetSnapshot(const std::string& id) const;

   private:
    ModuleManager();
    ~ModuleManager();
    // 模块实例的所有权根：业务上下文与输出在 Pipeline 排空后才允许销毁。
    struct ManagedInstance {
        ModuleSpec spec;
        std::shared_ptr<Workflow> workflow;
        std::vector<std::shared_ptr<Output>> outputs;
        std::shared_ptr<Pipeline> pipeline;
        ModuleSnapshot snapshot;
    };
    Status Sync(std::function<Status()> operation);
    StatusOr<uint64_t> Request(const std::string& kind, const std::string& id,
                               ConfigValue config = {},
                               uint32_t expected_revision = 0);
    Status Build(const RuntimeConfig& config);
    Status StartAll();
    Status StopAll();
    void Operate(uint64_t operation, std::string kind, std::string id,
                 ConfigValue config, uint32_t expected_revision);
    // 只保护注册实例、操作结果及缓存；不跨资源调用或排空等待持锁。
    mutable std::mutex mutex_;
    bool running_ = false;
    EngineConfig engine_;
    std::unordered_map<std::string, ManagedInstance> instances_;
    std::vector<std::shared_ptr<Pipeline>> pipelines_;
    uint64_t next_operation_ = 1;
    std::unordered_map<uint64_t, OperationResult> operations_;
    SoLoader so_loader_;
    // 单管理 worker 串行执行所有变更；数据路径只使用 ProcessPool/SinkPool。
    std::unique_ptr<ThreadPool> management_;
};
}  // namespace illuminator
