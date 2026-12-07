# Agent Note: ADR-010 批次内存由宿主 arena 持有

Status: implemented

## Problem

跨插件边界传递采样数据要控制每点调用开销和积压内存。插件与宿主使用不同分配器时，释放方还容易用错分配器。

## Decision

插件通过 `batch_begin`、`batch_series`、`batch_append_*` 向宿主预分配 arena 写入，一次 `step` 中成对 `commit` 或 `abort`。宿主统一管理内存、配额和释放。当前 builder 在提交时从暂存列编码到 slab 的 wire 区，提交后的队列交接转移不可变批次。 [批次构建](../../../../src/data/batch_builder.cc)

## Alternatives considered

- **逐条 `emit` 回调** 合约最小，每点要跨边界调用和复制，批量提交成本无法摊薄。
- **插件返回 owned batch** 可避免提交复制，但释放回调和分配器协定会进入 ABI。
- **共享内存 SPSC ring** 支持跨进程零拷贝，但同进程阶段要额外维护布局、内存序、回绕和双向背压，收益有限。

## Consequences

宿主能按配额提供明确的背压结果，插件无需交出私有分配器的所有权。当前提交包含暂存列到 wire 区的一次复制。自描述字节流为后续评估跨进程传输留出空间。

## Verification

`bazel test //src/data:data_test //src/plugin:plugin_test`。嵌套预算与混合采样下的峰值（V7）、以及高负载下是否应合并提交（V8）仍待实测。 [数据模型](../../../../docs/architecture/03-data-model.md)
