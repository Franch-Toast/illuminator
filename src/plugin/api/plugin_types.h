// ============================================================================
// 插件运行方式、调度状态与更新计划
// ============================================================================
//
// 这些类型描述“插件如何被调度”和“配置更新需要什么步骤”，不包含任何
// 线程/队列实现。具体执行由 core/engine 的 PluginPool / PluginExecutor 完成，
// PluginManager 只根据这些描述决定启停、暂停或重建。
// ============================================================================

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace illuminator {

// ---- 运行方式 ----
enum class PluginRunMode {
    kShared,     // 默认：与其他插件共享所属池的线程
    kDedicated,  // 固定一个线程（第三方 SDK/亲和性需求），仍只允许一个业务方法在途
    kProcess,    // 独立进程（本期不实现，返回 kUnimplemented）
};

inline const char* PluginRunModeToString(PluginRunMode mode) {
    switch (mode) {
        case PluginRunMode::kShared: return "shared";
        case PluginRunMode::kDedicated: return "dedicated";
        case PluginRunMode::kProcess: return "process";
    }
    return "unknown";
}

// ---- 调度状态 ----
// 与生命周期状态（Created/Running/Stopped 等）相互独立：一个生命周期正常的
// 插件在没有输入时调度状态仍是 kIdle。
enum class SchedulingState {
    kIdle,     // 无待处理输入
    kReady,    // 已进入待处理队列
    kRunning,  // 正在执行一次业务方法
    kWaiting,  // 因池容量/输出背压等待，不占线程
    kStopped,  // 已停止调度
    kFailed,   // 最近一次执行失败，等待人工/管理器处理
};

inline const char* SchedulingStateToString(SchedulingState state) {
    switch (state) {
        case SchedulingState::kIdle: return "idle";
        case SchedulingState::kReady: return "ready";
        case SchedulingState::kRunning: return "running";
        case SchedulingState::kWaiting: return "waiting";
        case SchedulingState::kStopped: return "stopped";
        case SchedulingState::kFailed: return "failed";
    }
    return "unknown";
}

// ---- 单次执行预算 ----
// 达到任一上限后让出线程并重新排队，避免高频插件长期占用 worker。
struct TurnBudget {
    size_t max_batches = 8;                    // 最多处理的批次数
    size_t max_bytes = 256 * 1024;             // 最多处理的字节数
    std::chrono::microseconds max_time{250};   // 最长执行时间
};

// ---- 更新方式 ----
enum class PluginUpdateKind {
    kOnline,           // 可在当前实例上直接 Reconfigure
    kPauseAndUpdate,   // 暂停输入、等待旧数据后更新
    kRestartPlugin,    // 需要重建插件实例
    kRestartHost,      // 需要重启宿主（线程池等全局参数）
    kUnsupported,      // 当前平台/配置不支持
};

inline const char* PluginUpdateKindToString(PluginUpdateKind kind) {
    switch (kind) {
        case PluginUpdateKind::kOnline: return "online";
        case PluginUpdateKind::kPauseAndUpdate: return "pause_and_update";
        case PluginUpdateKind::kRestartPlugin: return "restart_plugin";
        case PluginUpdateKind::kRestartHost: return "restart_host";
        case PluginUpdateKind::kUnsupported: return "unsupported";
    }
    return "unknown";
}

// 更新计划：说明本次配置变更需要哪一步骤。它不是运行时组件。
struct PluginUpdatePlan {
    PluginUpdateKind kind = PluginUpdateKind::kUnsupported;
    std::string reason;         // 人类可读说明
    bool may_gap = false;       // 是否可能产生采样间隙
    std::string platform;       // 能力检查涉及的平台（如 "linux"）
};

}  // namespace illuminator
