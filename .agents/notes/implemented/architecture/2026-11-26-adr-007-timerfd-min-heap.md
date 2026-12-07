# Agent Note: ADR-007 定时器使用绝对 timerfd 和最小堆

Status: implemented

## Problem

预计千级定时任务需要以稳定相位调度。任务取消、回调重入和同 tick 合并应容易验证，复杂度应与实际任务规模匹配。

## Decision

`TimerService` 使用用户态最小堆，POSIX 实现用 `CLOCK_MONOTONIC` timerfd 与 `TFD_TIMER_ABSTIME`。错过周期默认 `fire_once`，同一轮到期按批投递并对实例去重。当前 runtime 的 timing 线程约每 1 ms 驱动 `DispatchDue`，保留绝对 deadline 语义。

## Alternatives considered

- **分层时间轮** 能以常数复杂度处理插入和到期，对大型定时器集合有优势。千级规模下最小堆成本可控，时间轮级联、取消和跨槽的验证成本更高。
- **固定 tick 扫描全部定时器** 逻辑直接，每个周期的扫描成本随任务数量增长，空闲时仍会扫描。

## Consequences

堆操作为 `O(log n)`，实现集中处理排序、取消及重入。当前 1 ms 检查周期约束可期待的精度。若实测规模扩展后堆的 CPU 开销占主导，可在 `TimerService` 边界评估替换。

## Verification

`bazel test //src/core:timer_service_test` 覆盖相位、错过周期、批投递及回调内取消。 [TimerService](../../../../src/core/timer_service.cc) · [POSIX timerfd](../../../../src/core/platform/posix/posix_timer_fd.cc)
