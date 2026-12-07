# Agent Note: ADR-013 一期插件以同进程共享库加载

Status: implemented

## Problem

首期要验证插件加载、采样与 ABI 演进。本机可信插件可以共享内存，进程隔离则涉及 IPC、生命周期、日志与崩溃恢复。

## Decision

宿主以 `.so` 加载可信插件。插件与宿主共享进程和崩溃域。watchdog 负责检测与请求处置，无法抢占在插件中的同步 C 调用。CLI 对致命信号输出回溯并退出，重启交由外部 supervisor，仓库当前不提供 `restart_on_crash` 或 systemd 模板。

## Alternatives considered

- **子进程 + 共享内存** 提供故障隔离并可复用自描述批次，需维护共享内存、控制信令和进程回收。
- **子进程 + gRPC** 提供现成 RPC 模型并利于跨语言，实时批次需要新增编码传输，部署也要管理子进程和协议版本。

## Consequences

当前热插拔和批次交接直接使用 C ABI。可信边界在宿主进程外；单插件崩溃可中断全部采集，插件无独立资源限制。实际崩溃频率和丢失窗口是重访隔离的依据。 [ADR-009](2026-11-26-adr-009-c99-plugin-abi.md) · [ADR-010](2026-11-26-adr-010-host-owned-batch-arena.md)

## Verification

`bazel test //src/plugin:plugin_test //src/core:watchdog_test`。致命信号处理与退出行为可从 [CLI supervisor](../../../../src/cli/supervisor.cc)确认。实际插件导致整进程中断的频率尚无测量。
