// ============================================================================
// Illuminator 插件基础 API — 插件类型、基类、C ABI 接口
// ============================================================================
//
// 本文件是 Illuminator 插件系统的核心定义，包含：
// 1. PluginType 枚举 — 定义了四种插件类型
// 2. Plugin 基类 — 所有插件的抽象基类，定义生命周期接口
// 3. 描述符入口 — 供 .so 动态库插件使用，实例仍需兼容 C++ SDK
//
// 插件生态的三个层次：
// ======================
// 1. 内置插件（Builtin）：编译时静态链接，通过 IL_REGISTER_* 宏注册
//    → 性能最优，零额外开销，适合核心功能的插件
//
// 2. 共享库插件（.so）：运行时通过 dlopen 加载的动态库
//    → 通过 C ABI 接口（IlPluginDescriptor）与主程序交互
//    → 用户可自行开发和替换，无需重新编译主程序
//
// 3. WASM 插件：通过 WebAssembly 沙箱加载的插件
//    → 安全隔离，适合不可信第三方的插件
//    → 当前为预留框架（stub），完整实现需要集成 WASM 运行时
// ============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <memory>

#include "core/common/config.h"
#include "core/common/status.h"
#include "core/common/data_batch.h"
#include "plugin/api/plugin_types.h"

namespace illuminator {

// ---- 插件类型枚举 ----
// 每种类型对应流水线中的一个不同阶段
enum class PluginType {
    kSource,       // 数据源：负责产生原始观测数据
    kProcessor,    // 处理器：对数据进行实时转换
    kAggregator,   // 聚合器：在时间窗口内缓冲和聚合数据
    kSink,         // 数据出口：将数据写入目标位置
};

// 插件类型转字符串，用于日志和调试输出
inline const char* PluginTypeToString(PluginType type) {
    switch (type) {
        case PluginType::kSource:     return "source";
        case PluginType::kProcessor:  return "processor";
        case PluginType::kAggregator: return "aggregator";
        case PluginType::kSink:       return "sink";
    }
    return "unknown";
}

// ---- Plugin 抽象基类 ----
// 所有插件的公共接口，定义了插件的基本属性和生命周期。
// 各阶段插件（Source/Processor/Aggregator/Sink）在此基础上扩展专属方法。
//
// 生命周期：
//   构造 → Init(config) → Start() → [运行] → Stop() → 析构
//
// 其中 Init/Start/Stop 都返回 Status，便于统一错误处理。
// 默认实现返回 Ok()，插件可按需覆写。
class Plugin {
public:
    virtual ~Plugin() = default;

    // ---- 插件标识 ----
    // 名称（如 "cpu_utilization"、"stack_symbolizer"）
    virtual const char* Name() const = 0;
    // 版本号
    virtual const char* Version() const = 0;
    // 插件类型
    virtual PluginType Type() const = 0;

    // ---- 生命周期方法 ----
    virtual Status Init(const ConfigValue& config) { return Status::Ok(); }
    virtual Status Start() { return Status::Ok(); }
    virtual Status Stop() { return Status::Ok(); }

    // ---- 统一控制接口（四类插件共享） ----
    // 不支持的更新必须返回 kUnimplemented，不能静默成功；调用方据此选择
    // 暂停后更新或重建插件。
    virtual Status Reconfigure(const ConfigValue& /*config*/) {
        return Status::Error(StatusCode::kUnimplemented,
                             "Reconfigure not supported by this plugin");
    }

    // 暂停/恢复采集或输入。默认空操作；需要关闭探针/门控的插件覆写。
    virtual Status Pause() { return Status::Ok(); }
    virtual Status Resume() { return Status::Ok(); }

    // 检查真实平台能力（权限、内核特性、设备等）。不满足时返回
    // kUnavailable/kPermissionDenied，不能以 stub 启动后一直无数据。
    virtual Status CheckSupport() const { return Status::Ok(); }

    // 说明给定目标配置需要如何更新（在线/暂停/重建/重启宿主）。
    virtual StatusOr<PluginUpdatePlan> PlanUpdate(
        const ConfigValue& /*desired*/) const {
        PluginUpdatePlan plan;
        plan.kind = PluginUpdateKind::kUnsupported;
        plan.reason = "plugin does not support configuration updates";
        return plan;
    }

    // 运行方式：默认为共享池。dedicated/process 由 PluginManager 校验。
    virtual PluginRunMode RunMode() const { return PluginRunMode::kShared; }

    // True when plugin started in idle/degraded mode (e.g. missing BPF object).
    virtual bool IsStub() const { return false; }
};

}  // namespace illuminator

// ============================================================================
// 共享库描述符入口 — 当前实例仍采用 C++ SDK
// ============================================================================
// 当前 PluginManager 将 create 返回值转换为 C++ 插件指针，并由宿主 delete。
// 该接口尚不提供跨工具链的纯 C ABI 或自定义 destroy 调用保证。
// 使用 extern "C" 确保 C++ 编译器不会对函数签名进行名称修饰（Name Mangling），
// 使得 dlopen/dlsym 能够正确找到导出符号。
//
// 每个 .so 插件必须导出一个名为 "illuminator_plugin_describe" 的函数，
// 返回一个指向 IlPluginDescriptor 结构体的指针，描述插件的基本信息。
extern "C" {

// 主机 Plugin API 版本 — 插件加载时校验此值以确保 ABI 兼容
#define IL_PLUGIN_API_VERSION 1

// 插件描述符结构体
struct IlPluginDescriptor {
    uint32_t api_version;   // 必须等于 IL_PLUGIN_API_VERSION
    const char* name;       // 插件名称
    const char* version;    // 插件版本
    uint32_t type;    // 插件类型（illuminator::PluginType 转为 uint32_t）
    void* (*create)(const char* config_json);  // 创建插件实例的工厂函数
    int   (*process)(void* ctx, void* input, void* output);  // 数据处理函数
    void  (*destroy)(void* ctx);              // 销毁插件实例的析构函数
};

// 导出函数类型：每个 .so 必须提供此签名的函数
typedef const IlPluginDescriptor* (*IlPluginDescribeFn)();

// 导出符号名称常量，dlsym 搜索时的键
#define IL_PLUGIN_EXPORT_NAME "illuminator_plugin_describe"

}  // extern "C"
