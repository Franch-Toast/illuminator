# Agent Note: ADR-005 固定线程车道并隔离阻塞采集

Status: implemented

## Problem

`/proc` 读取及 eBPF ring drain 等操作可能阻塞。插件增加时，线程数和其他插件可得到的执行资源需要可预测，生命周期转换也需要串行。

## Decision

compute 车道下设独立的 blocking 子池，按 `IL_CAP_BLOCKING_STEP` 路由。server 使用固定线程池，management 串行处理生命周期，另有专用 timing 与 L1 线程。四类车道的原设计预留 Reactor，当前 runtime 由 timing 车道驱动 `TimerService`；独立 Reactor 线程仍待裁决，见 [ADR-008](2026-11-26-adr-008-fixed-execution-pools.md)。

## Alternatives considered

- **每插件一线程** 容易隔离单个阻塞调用，实例增长会线性抬高线程、调度及内存成本。
- **所有工作共用单池** 编排简单，少量慢插件就能占满普通 worker。
- **单设通用 IO 车道** 可以把阻塞来源独立建模，当前只需要区分两类 step，blocking 子池已经提供资源隔离。

## Consequences

活跃插件实例数与 WS 连接数都不直接决定线程数。部署需要为 `compute_threads`、`blocking_threads`、`server_threads` 配额；能力位声明错误会造成误路由，watchdog 只能检测阻塞。

## Verification

从 [runtime 装配](../../../../src/runtime/runtime.cc)和 [scheduler runner](../../../../src/runtime/scheduler_runner.cc)核对启动线程和路由。`bazel test //src/core:thread_pool_test //src/runtime:runtime_test`。 [运行时规格](../../../../docs/architecture/01-runtime.md)
