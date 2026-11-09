// ============================================================================
// Illuminator 插件管理器 — 配置驱动的实例生命周期
// ============================================================================
//
// 职责：
//   1. 从目录加载 .so 插件并桥接到 PluginRegistry（原有能力）；
//   2. ApplyConfig：按 RuntimeConfig 创建插件实例、初始化、装配 Pipeline；
//   3. Start/Stop：下游到上游启动、上游到下游停止；
//   4. Pause/Resume/Reconfigure/RemoveInstance：进程内生命周期操作；
//   5. 记录每次操作的 ID、结果，以及实例的 desired/applied 状态与版本。
//
// 并发模型：
//   - 所有管理操作由 management_threads（当前为调用者线程）串行执行，
//     内部用 mutex_ 保护状态；
//   - 插件业务方法仍由 PluginPool 调度执行；Pause/Reconfigure 通过
//     Pipeline::PausePlugin 等待在途 turn 结束，避免与业务并发；
//   - 不在调度器 worker 中回调 PluginManager。
//
// 本实现刻意保持同步语义：操作返回时结果已确定，OperationId 仅用于
// 查询/审计。这样 CLI 与测试无需轮询，也不引入额外线程。
// ============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/common/config.h"
#include "core/common/logging.h"
#include "core/common/status.h"
#include "plugin/infra/plugin_registry.h"
#include "plugin/infra/so_loader.h"

namespace illuminator {

class Pipeline;  // 只在实现文件中使用，避免管理头暴露引擎细节

// 实例快照：供 CLI/测试查询，不包含插件内部状态。
struct PluginSnapshot {
    std::string id;
    std::string type;
    std::string role;              // source/processor/aggregator/sink
    std::string run_mode;
    std::string desired_state;
    std::string applied_state;
    uint32_t desired_revision = 0;
    uint32_t applied_revision = 0;
    std::string last_error;
    std::string pipeline;
};

// 管理操作结果（同步完成）。
struct OperationResult {
    uint64_t id = 0;
    std::string kind;
    std::string instance;
    Status status;
    uint32_t revision = 0;
};

class PluginManager {
public:
    static PluginManager& Instance() {
        static PluginManager instance;
        return instance;
    }

    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // ---- 动态库插件加载（原有能力） ----
    Status LoadPluginsFromDirs(const std::vector<std::string>& dirs);

    PluginRegistry& Registry() { return PluginRegistry::Instance(); }
    const SoLoader& Loader() const { return so_loader_; }
    void PrintRegisteredPlugins() const;

    // ---- 配置与生命周期 ----
    // ApplyConfig 只创建/初始化实例并装配 Pipeline，不启动业务；
    // 运行中再次调用返回 kConflict（先 Stop）。
    Status ApplyConfig(const RuntimeConfig& config);
    Status Start();
    Status Stop();
    bool IsRunning() const;
    bool HasAppliedConfig() const;

    // ---- 实例操作 ----
    StatusOr<uint64_t> Pause(const std::string& id);
    StatusOr<uint64_t> Resume(const std::string& id);
    // expected_revision 非 0 时必须等于当前 applied_revision，否则 kConflict。
    StatusOr<uint64_t> Reconfigure(const std::string& id,
                                   const ConfigValue& config,
                                   uint32_t expected_revision);
    // 运行中仅允许删除 Sink（动态 Sink 路径）；其他角色需先 Stop。
    StatusOr<uint64_t> RemoveInstance(const std::string& id);

    // ---- 查询 ----
    StatusOr<OperationResult> GetOperation(uint64_t id) const;
    StatusOr<PluginSnapshot> GetSnapshot(const std::string& id) const;

private:
    // 构造/析构在实现文件中定义：Pipeline 在此头文件里是不完整类型，
    // vector<unique_ptr<Pipeline>> 的销毁必须在能看到完整类型的 TU 中生成。
    PluginManager();
    ~PluginManager();

    struct ManagedInstance {
        PluginInstanceSpec spec;
        std::shared_ptr<Plugin> plugin;
        std::string role;
        std::string pipeline;
        std::string applied_state = "stopped";
        uint32_t applied_revision = 0;
        std::string last_error;
    };

    ManagedInstance* FindInstanceLocked(const std::string& id);
    const ManagedInstance* FindInstanceLocked(const std::string& id) const;
    Pipeline* FindPipelineLocked(const std::string& name);

    Status BuildLocked(const RuntimeConfig& config);
    void ClearLocked();
    Status ApplyDesiredStateLocked();
    uint64_t RecordOperationLocked(const std::string& kind,
                                   const std::string& instance,
                                   const Status& status,
                                   uint32_t revision = 0);

    mutable std::mutex mutex_;
    bool running_ = false;
    bool applied_ = false;
    EngineConfig engine_;
    std::vector<ManagedInstance> instances_;
    std::vector<std::unique_ptr<Pipeline>> pipelines_;
    uint64_t next_operation_ = 1;
    std::unordered_map<uint64_t, OperationResult> operations_;
    SoLoader so_loader_;
};

}  // namespace illuminator
