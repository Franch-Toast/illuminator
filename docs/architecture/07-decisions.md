# 07 · 原 ADR 链接

下列标题保留旧 ADR 的链接锚点，并指向承载相应决定的 Note 或架构文档。新增和变更决策按 [AGENTS.md](../../AGENTS.md) 维护。

迁移前的原文保存在 Git 提交 `1f5726c`，可运行 `git show 1f5726c:docs/architecture/07-decisions.md` 查看。

## ADR-001 卸载策略默认 `auto`

[阅读 ADR-001 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-001-plugin-unload-auto.md)

## ADR-002 HTTP/WS 用 Boost.Beast + Asio

[阅读 ADR-002 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-002-beast-asio-transport.md)

## ADR-003 前端 pnpm 独立构建 + genrule 打包

[阅读 ADR-003 的决策笔记](../../.agents/notes/implemented/process/2026-11-26-adr-003-frontend-build-and-packaging.md)

## ADR-004 一期范围收窄

[一期目标与范围](README.md#21-目标一期必须达成)

## ADR-005 四类线程车道

[阅读 ADR-005 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-005-thread-lanes.md)

## ADR-006 预算保留 `IL_STEP_MORE`，不实现多 turn 续跑

[阅读 ADR-006 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-006-cooperative-step-budget.md)

## ADR-007 定时器用 timerfd + 最小堆，不做时间轮

[定时器方案与取舍](01-runtime.md#4-定时器)

## ADR-008 单 Reactor + 固定有界池

[固定有界执行池与线程车道（ADR-005）](../../.agents/notes/implemented/architecture/2026-11-26-adr-005-thread-lanes.md)

## ADR-009 插件走纯 C99 ABI

[阅读 ADR-009 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-009-c99-plugin-abi.md)

## ADR-010 宿主 slab batch 交接

[阅读 ADR-010 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-010-host-owned-batch-arena.md)

## ADR-011 series 字典 + 列式类型化 payload

[阅读 ADR-011 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-011-series-dictionary-columnar-data.md)

## ADR-012 REST 控制面 + WS 二进制数据面

[阅读 ADR-012 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-012-rest-control-ws-data.md)

## ADR-013 插件同进程 `.so`，进程隔离留二期

[阅读 ADR-013 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-013-in-process-plugins.md)

## ADR-014 L1 聚合放 core，插件只做 L0 采样

[阅读 ADR-014 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-014-host-side-aggregation.md)

## ADR-015 前端 schema 驱动面板 + 注册表回落

[阅读 ADR-015 的决策笔记](../../.agents/notes/implemented/architecture/2026-11-26-adr-015-schema-driven-panels.md)

## ADR-016 WS 每连接 strand + 单 `async_write`；对外统一 epoch ns；`series_id` 不复用

[WS 写入与重同步（ADR-012）](../../.agents/notes/implemented/architecture/2026-11-26-adr-012-rest-control-ws-data.md) · [采样时间域（ADR-014）](../../.agents/notes/implemented/architecture/2026-11-26-adr-014-host-side-aggregation.md) · [series ID 生命周期（ADR-011）](../../.agents/notes/implemented/architecture/2026-11-26-adr-011-series-dictionary-columnar-data.md)
