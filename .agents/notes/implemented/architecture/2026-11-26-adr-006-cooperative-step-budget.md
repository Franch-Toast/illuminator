# Agent Note: ADR-006 保留 IL_STEP_MORE，当前调度采用单次协作式 step

Status: implemented

## Problem

跨 turn 续跑可提高单实例吞吐，但需要定义打断、上下文保留、预算耗尽及与配置变化交错的行为。CPU 采样场景需要先保持单次调用可控，又给 ABI 留下演进空间。

## Decision

ABI 保留 `IL_STEP_MORE`。`Lifecycle::step` 看到该位时增加 `step_more_ignored`，宿主将调用按本轮已完成收口。插件在一次 `step` 内自行切片并遵守协作预算。

## Alternatives considered

- **实现最多 8 turns 的完整续跑状态机** 可以分摊大任务，早期 CPU 采样的单次工作量不足以抵消续跑与生命周期交错的复杂性。
- **只保留协作预算并去掉 ABI 位** 接口更小，但将来需要续跑时要增加边界上的表达能力。

## Consequences

宿主维护的调度状态少，新增续跑能力可沿用现有 ABI 位。插件必须自行完成单次调用；遇到持续预算超限且插件侧切片无法解决时，再评估最大 turns 与上下文快照。

## Verification

`bazel test //src/plugin:plugin_test //src/core:scheduler_test`。`plugin_test` 断言 `step_more_ignored()`，可结合 [ABI](../../../../src/abi/il_plugin.h)和 [Lifecycle](../../../../src/plugin/lifecycle.cc)核对。
