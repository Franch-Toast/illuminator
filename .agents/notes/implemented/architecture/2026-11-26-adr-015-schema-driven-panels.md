# Agent Note: ADR-015 插件 schema 驱动面板，前端使用注册表和回落

Status: implemented

## Problem

插件需要持续新增指标和面板。同一份前端也可能遇到更新的插件 schema，未知面板应能独立降级。

## Decision

插件的 `ui_schema_json` 声明 `panels[]`，前端通过 `panelRegistry` 按 `type` 选择组件，未知类型渲染只读 `JsonPanel`。布局按 `featureId` 持久化在 `localStorage`，新增面板接在已保存的排序后，存储不可用时使用内存。 [面板注册表](../../../../web/src/panels/registry.tsx) · [布局实现](../../../../web/src/state/layout.ts)

## Alternatives considered

- **每插件编写页面和路由** 可提供完全定制的交互，每次新增插件都需要前端改动和发布。
- **通用布局编辑器或 DSL** 可表达更复杂布局，首期会引入比监控面板所需更高的协议和编辑成本。

## Consequences

声明已有可视化类型即可接入新指标，新的可视化能力需要注册组件。schema 成为插件契约，字段形状与面板数量受校验。原状态里的前端 64 KiB 字节上限仍未实现，ESM 视图插件留待后续。 [ADR-004](../feature/2026-11-26-adr-004-phase-one-scope.md)

## Verification

`pnpm -C web test` 覆盖未知类型回落、旧布局迁移和存储不可用等路径。 [前端规格](../../../../docs/architecture/05-frontend.md)
