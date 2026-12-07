# Agent Note: ADR-003 前端由 pnpm 构建，Bazel 装配可嵌入资产

Status: implemented

## Problem

项目要同时支持前端独立迭代和二进制内嵌静态资源。当前单前端应用缺少共享 JS 包，集成成本需要与构建图的收益相称。

## Decision

`web/` 使用 pnpm 和 Vite 构建。`//web:dist` 通过 genrule 调用 `web/scripts/build_web.sh` 产出 `web_dist.tar`，`//src/server:web_assets` 将其转换为可嵌入的 `web_assets.cc`。默认后端目标使用 stub，完整 Web 二进制选择 `//src/cli:illuminator_web`，也可用 `--web-root` 指定外部资源。 [前端构建规则](../../../../web/BUILD) · [静态资源装配](../../../../src/server/BUILD)

## Alternatives considered

- **`aspect_rules_js` + `js_binary`** 可以统一依赖图和细粒度缓存。原评审遇到 lockfile、hoisting 和 BCR 兼容成本，单一应用暂时很少受益。
- **仅运行时读取资产目录** 可以省掉 Bazel 归档链路，但部署需要分发和匹配前端资源。

## Consequences

前端使用标准 pnpm 工具链，构建集成故障集中在资产目标。`//web:dist` 依赖 PATH 中的 Node/pnpm 和网络，采用 `no-sandbox` 与 `requires-network`。仅后端的构建可选择 stub。

## Verification

前端 CI 使用 Node 22，分别执行 `pnpm -C web build` 和 `bazel build //web:dist`。容器网络、pnpm store 缓存命中和可重复构建仍是 V2 的验证项。 [前端 CI](../../../../.github/workflows/ci.yml) · [工程文档](../../../../docs/architecture/06-engineering.md)
