# Agent Note: ADR-004 一期以插件端到端接入作为交付边界

Status: implemented

## Problem

需求同时覆盖监控运行时、可视化和高级分析。若同一阶段交付多种持久化、渲染和分析机制，就难以独立验证新增插件能否以低成本接入。

## Decision

一期以运行时、插件 ABI 与热插拔、数据聚合、REST/WS、React 前端和 `cpu_proc` 跑通端到端。持久化、前端 ESM 视图插件、profile/栈采样、通用 DAG 和插件依赖解析留待后续。原 ADR 把 `cpu_ebpf` 列入一期草案，当前已交付范围见[项目 README](../../../../README.md)及[工程文档](../../../../docs/architecture/06-engineering.md)，`cpu_ebpf` 没有实现，eBPF workflow 检测不到目标时跳过。

## Alternatives considered

- **按最初需求全量交付** 可以同时验证更多使用场景。持久化、符号化和 ESM 版本边界各自有较高的验证成本，会分散一期对插件边界的验证。

## Consequences

新 source 插件可通过统一 ABI 接入，前端能通过注册表回落处理未知面板。ABI 将 `IL_KIND_SINK`、`IL_CAP_PROFILE`、`IL_TYPE_PROFILE` 留作预留，L3 留给 sink；这些预留值要等真正接线后才代表可用能力。测试目标覆盖核心链路，完整插件 conformance 套件与浏览器 E2E 仍有缺口。

## Verification

用 [CPU 端到端脚本](../../../../src/cli/e2e_cpu.py)检查 REST 启停、指标查询和配置更新，用 [WS 集成测试](../../../../src/server/ws_test.cc)或 `src/cli/loadgen.py` 检查数据面。各阶段目标及现状见[工程文档](../../../../docs/architecture/06-engineering.md)。
