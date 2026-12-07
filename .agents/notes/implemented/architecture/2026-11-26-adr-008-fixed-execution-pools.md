# Agent Note: ADR-008 宿主采用固定有界执行池

Status: implemented

## Problem

监控实例增加时，需要控制线程栈、TLS、调度开销和采集延迟。热插拔与数据共享的成本也需要符合一期本机可观测性场景。

## Decision

生产 runtime 使用固定大小 compute/blocking 池与有界队列，通过 scheduler 的 band、预算和实例闸门实现公平调度，插件作为同进程 `.so` 加载。原 ADR 的事件源目标是共享单 Reactor，`core::Reactor` 及 POSIX 实现已存在，生产 runtime 目前由 timing 线程轮询驱动定时器。单 Reactor 的生产装配与吞吐仍待验证。 [ADR-005](2026-11-26-adr-005-thread-lanes.md) · [ADR-013](2026-11-26-adr-013-in-process-plugins.md)

## Alternatives considered

- **每插件一线程** 容易分配执行上下文，线程数和栈内存按实例增长，公平性主要交给 OS 调度。
- **每插件一进程** 提供最强的崩溃隔离，增加 IPC、序列化、进程生命周期、热插拔协议和 crash 回收。

## Consequences

宿主侧显式分配预算与队列容量，插件同进程共享批次。故障隔离仍取决于进程边界，watchdog 只能协作处理超时。扩张到新量级前，需要用吞吐与延迟结果判断是否值得接入或分片 Reactor。

## Verification

`bazel test //src/core:reactor_test //src/core:scheduler_test //src/core:thread_pool_test //src/runtime:runtime_test`。架构文档记有 100 实例 × 1 Hz 加 50 WS 连接的短压测；1 000 实例目标及 15 分钟 soak 仍待测（V3）。 [运行时实现状态](../../../../docs/architecture/01-runtime.md#实现状态2026-11-28)
