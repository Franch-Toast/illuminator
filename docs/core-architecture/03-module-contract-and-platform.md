# 03 模块开发、复用组件和平台边界

[架构总览](../core-architecture-redesign.md)。模块 SDK 位于 `src/modules/api/module_api.h`；执行协议位于 `src/core/engine/workflow.h`。

## 扩展单位是完整业务

一个 Module 工厂创建 `shared_ptr<Workflow>`。管理器的托管实例拥有模块配置、工作流、输出对象和 Pipeline。`Workflow` 本身没有调度线程，其回调捕获资源上下文。管理器创建并绑定一条 Pipeline 后，所有业务事件由这一条执行设施处理。

内部组件是普通 C++ 类。`SystemCpuSource::Collect`、`OnCpuProfileSource::Collect` 和 `StackSymbolizerProcessor::Process` 保留自然业务接口，不继承 Plugin、不单独注册、不独立管理。类名中的 Source/Processor 只说明职责，不再代表运行时角色基类。

输出使用 `Output`：`Init / Start / Write / Flush / Stop` 及可选 Pause/Resume、CheckSupport、InputTypes、ResourceInfo。它与 Workflow 没有继承关系，也不接收通用“执行节点”请求。

## 最小工作流

```cpp
struct Context {
    MyCollector collector;
    MyProcessor processor;
};
std::shared_ptr<illuminator::Workflow> CreateMyWorkflow() {
    auto ctx = std::make_shared<Context>();
    auto workflow = std::make_shared<illuminator::Workflow>();
    workflow->name = "my_business";
    workflow->triggers = [] {
        return std::vector<illuminator::WorkflowTrigger>{{
            illuminator::WorkflowEventKind::kTimer,
            std::chrono::milliseconds(1000), -1, 0}};
    };
    workflow->init = [ctx](const auto& config) {
        return ctx->collector.Init(config);
    };
    workflow->run = [ctx](const auto& event, auto&, auto& output) {
        if (event.kind != illuminator::WorkflowEventKind::kTimer)
            return illuminator::Status::Ok();
        auto batch = ctx->collector.Collect();
        if (!batch.ok()) return batch.status();
        auto result = ctx->processor.Process(*batch);
        return result.ok() ? output.Emit(*result) : result.status();
    };
    return workflow;
}
illuminator::ModuleRegistry::Instance().Register(
    "my_business", CreateMyWorkflow);
```

工厂每次创建独立 Context 和 Workflow；管理器会拒绝同一配置内重复使用可变对象。

应明确声明 `output_types` 和 `triggers`。定时触发要求正 interval；fd 触发要求有效 fd。每个同种事件的触发 id 在模块内唯一。绑定后的 Workflow 描述与回调不允许由调用方并发修改。

## 资源生命周期

`init` 解析并校验配置；`check_support` 验证平台能力；`start` 启用资源；`pause` 静默生产；`resume` 恢复生产；`stop` 释放资源。模块拥有资源能力，但统一启停顺序由 Pipeline 控制。

回调不全是必填：只要求 `run`；无资源的模块可省略资源回调。`reconfigure` 缺省返回需要重建模块，避免更新请求看似成功却无效果。更新应先完整验证再改状态，失败保持原有效配置。

共享上下文不能捕获短生命周期裸指针。停止未完成前不得销毁资源，`stop` 失败时须允许重试；最好保持幂等。构造与 init 不应开始后台生产，启动资源应放在 start。

## 长业务怎样续跑

On-CPU 内置业务在第 0 阶段读取累计 map、计算增量，将批次存入 `progress.batch`，记录下一阶段为符号化并 Yield。后续调用继续处理同一个事件，不重复采样。

`progress.stage` 的含义属于业务；Pipeline 不解释阶段号、不注册阶段工厂。`phase` 只供诊断展示，不是可以独立启停的组件 id。一个阶段本身如果非常昂贵，模块还需把循环拆成多个有界段；仅在函数末尾 Yield 无法降低这个长函数的占用时间。

Flush/EndInput 也必须遵循相同规则。业务可忽略无需处理的 Flush；具有聚合窗口的模块应先发布最后批次，再返回完成，让 Pipeline 将输出 Flush 排在这些批次之后。On-CPU 在 EndInput 时允许读取已暂停的后端，输出最后增量。

## 动态库

共享库导出 `illuminator_module_describe()`，返回 API 3 `IlModuleDescriptor`。create 返回 `Workflow*`，destroy 由库释放。必须使用兼容的 C++ 编译器、标准库和 SDK；这不是稳定的跨语言 C ABI。

SoLoader 用 dlopen(RTLD_NOW | RTLD_LOCAL) 加载，只接受允许目录下真实路径，拒绝缺失符号、错误版本和不完整描述符。注册工厂和创建实例都持有库 token，确保 callbacks/context 在销毁前库仍有效。API 1/2 插件导出符号与 API 3 不同，旧库会明确拒绝，必须重建为完整模块。

## 平台和能力

核心的事件协议不包含 Linux 原生类型，Linux 后端使用 epoll。当前真实采集器依赖 Linux `/proc` 或 eBPF；非 Linux 平台不能仅通过编译核心头文件就被宣称为可运行。QNX 后端及其采集模块尚未实现。

默认构建的 On-CPU 后端明确返回 unavailable；启用 `--config=ebpf` 才选择 libbpf 后端。能力探测与权限失败必须上报，不能静默退化为成功但无数据。
