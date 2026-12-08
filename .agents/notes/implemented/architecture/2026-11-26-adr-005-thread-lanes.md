# Agent Note: ADR-005 固定线程车道并隔离阻塞采集

Status: implemented

## Problem

`/proc` 读取及 eBPF ring drain 等操作可能阻塞。插件增加时，线程数和其他插件可得到的执行资源需要可预测，生命周期转换也需要串行。

## Decision

宿主使用固定大小的 compute、blocking 和 server 线程池。compute 与 blocking 各自使用有界队列，按 `IL_CAP_BLOCKING_STEP` 路由。调度器用优先级带、带内轮转和协作式预算管理执行机会，并通过实例闸门保证每实例最多一个在途任务。management 串行处理生命周期，timing 驱动 `TimerService`，L1 消费采样批次。生产 runtime 预留 Reactor 车道，epoll 事件源的接线仍待裁决。插件进程边界见 [ADR-013](2026-11-26-adr-013-in-process-plugins.md)。

## Alternatives considered

- **每插件一线程** 容易隔离单个阻塞调用，实例增长会线性抬高线程、调度及内存成本。
- **所有工作共用单池** 编排简单，少量慢插件就能占满普通 worker。
- **单设通用 IO 车道** 可以把阻塞来源独立建模，当前只需要区分两类 step，blocking 子池已经提供资源隔离。

## Consequences

宿主线程规模由部署配置决定。部署需要为 `compute_threads`、`blocking_threads`、`server_threads` 分配资源。能力位声明错误会造成误路由，watchdog 只能检测阻塞。参考目标负载下的吞吐、延迟与定时精度，判断是否需要接入或分片 Reactor。

## Verification

`bazel test //src/core:thread_pool_test //src/core:scheduler_test //src/core:reactor_test //src/runtime:runtime_test`。Reactor 单测验证接口与事件语义，生产接线及千实例长时间压测仍待验证（V3）。[运行时装配](../../../../src/runtime/runtime.cc) · [调度路由](../../../../src/runtime/scheduler_runner.cc) · [运行时验证缺口](../../../../docs/architecture/01-runtime.md#未实现--未验证)
