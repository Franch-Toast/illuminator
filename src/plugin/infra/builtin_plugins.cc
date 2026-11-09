#include "plugin/infra/builtin_plugins.h"
#include "plugin/infra/plugin_registry.h"
#include "plugin/processors/stack_symbolizer/stack_symbolizer_processor.h"
#include "plugin/sinks/folded_stack/folded_stack_sink.h"
#include "plugin/sinks/recording_sink/recording_sink.h"
#include "plugin/sources/on_cpu_profile/on_cpu_profile_source.h"
#include "plugin/sources/process_cpu/process_cpu_source.h"
#include "plugin/sources/system_cpu/system_cpu_source.h"
#include "plugin/sources/system_disk/system_disk_source.h"
#include "plugin/sources/system_memory/system_memory_source.h"
#include "plugin/sources/system_network/system_network_source.h"

namespace illuminator {

// 所有内置插件在这里集中注册。采集类插件由 PluginRegistry 的工厂函数
// 按 type 创建；配置和生命周期由 PluginManager 统一管理。
void RegisterBuiltinPlugins() {
    static const bool registered = [] {
        PluginRegistry& registry = PluginRegistry::Instance();

        registry.RegisterSink("recording", [] {
            return std::make_unique<RecordingSink>();
        });

        registry.RegisterSource("system_cpu", [] {
            return std::make_unique<SystemCpuSource>();
        });
        registry.RegisterSource("system_memory", [] {
            return std::make_unique<SystemMemorySource>();
        });
        registry.RegisterSource("system_disk", [] {
            return std::make_unique<SystemDiskSource>();
        });
        registry.RegisterSource("system_network", [] {
            return std::make_unique<SystemNetworkSource>();
        });
        registry.RegisterSource("process_cpu", [] {
            return std::make_unique<ProcessCpuSource>();
        });
        registry.RegisterSource("on_cpu_profile", [] {
            return std::make_unique<OnCpuProfileSource>();
        });

        registry.RegisterProcessor("stack_symbolizer", [] {
            return std::make_unique<StackSymbolizerProcessor>();
        });
        registry.RegisterSink("folded_stack", [] {
            return std::make_unique<FoldedStackSink>();
        });
        return true;
    }();
    (void)registered;
}

}  // namespace illuminator
