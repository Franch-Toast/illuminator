# 05 · 前端

> 读者：实现 `web/` 的前端工程师、写插件 `ui_schema_json` 的插件作者。
> 前置：[03-data-model.md](03-data-model.md)（WS 帧与字典）、[04-control-plane.md](04-control-plane.md)（REST 与 operation）。
> 技术栈：React 18 + Vite + TypeScript + Tailwind v4；图表 uPlot + ECharts；状态 zustand + @tanstack/react-query。
> UI 用 **shadcn/ui（new-york 风格）组件源码 + Radix**（`radix-ui@1.8.1`），组件落在 `web/src/components/ui/`，不跑 shadcn CLI。

## 1. 设计目标

| 目标 | 手段 |
|------|------|
| 插件持续新增不需改前端代码 | 面板由 `ui_schema_json` 声明，`panelRegistry` 按 `type` 分发 |
| 旧前端打开新插件不白屏 | 未知 `type` 回落为 `JsonPanel`（只读展示），不抛错 |
| 高频曲线不卡主线程 | 二进制解码在 Web Worker，主线程只做渲染 |
| 布局可扩展且不覆盖用户手工调整 | 新面板追加到栅格尾部；用户布局按 featureId 存 localStorage（v2，见 §10） |
| 配置修改有确定闭环 | 表单 → PATCH（带 revision）→ 202 → 轮询/事件 → 成功清脏 |

一期**不做**：前端 ESM 视图插件热挂载（运行时加载第三方 JS 包）、火焰图、树形拓扑编辑、多用户协作。

## 2. 目录与构建

```
web/
├── index.html
├── package.json
├── pnpm-lock.yaml
├── vite.config.ts          # Tailwind v4 走 @tailwindcss/vite 插件，没有 tailwind.config.ts
├── tsconfig.json
└── src/
    ├── main.tsx
    ├── app/                 # AppShell、TopBar、FeatureSidebar、OverviewPage、FeaturePage、SettingsSheet、queries
    ├── api/                 # REST 客户端、类型定义、mock
    ├── ws/                  # 连接、帧解析、订阅协调、points、sequence
    ├── workers/             # decode.worker.ts（二进制解码）
    ├── state/               # zustand stores（布局持久化）
    ├── panels/              # panelRegistry + 各类型面板实现 + PanelBoundary
    ├── charts/              # uPlot（TimeChart）与 ECharts（HeatChart：热力/仪表/柱/饼）
    ├── forms/               # schema → 表单（react-hook-form + zod）
    ├── lib/                 # formatValue 等工具
    └── components/ui/       # shadcn 风格组件（Button/Input/Card/Badge 等）+ Radix
```

> Tailwind v4 用 CSS-first 配置：入口 `web/src/app/style.css` 里的 `@import "tailwindcss"`，主题变量写在 `:root`，**不存在** `tailwind.config.ts`。

构建方式（已定）：

- **pnpm 独立构建**，前端不进入 Bazel 依赖图（不引入 aspect_rules_js）；
- Bazel 用 `genrule` 调 `scripts/build_web.sh`（`pnpm install --frozen-lockfile && pnpm build`）产出 `web_dist.tar`，再生成 `web_assets.cc` 编译进二进制；
- 开发期 `pnpm dev`（Vite dev server，代理 `/api` 到 `127.0.0.1:8090`），不经过 Bazel。

```bash
# 本地开发
cd web && pnpm install && pnpm dev

# 前端单测
cd web && pnpm test        # vitest

# 打包（Bazel 目标，见 06-engineering.md）
bazel build //web:dist
```

> **V2（部分落地，仍非 hermetic）**：`genrule` 内 `pnpm install` 需要网络，已按 `tags = ["no-sandbox", "requires-network"]` 配置；容器内 registry 与 pnpm store 缓存的可重复性仍未实测，无网 CI 用 `web_assets_stub`。

## 3. 布局

```
┌────────────────────────────────────────────────────────────────────────────┐
│ 顶栏：logo · 全局状态徽标(●ok/●degraded/●down) · 时间范围 · 主题           │
├──────────────┬─────────────────────────────────────────────────────────────┤
│ 功能栏        │  概览页：健康卡 / 功能卡(sparkline) / 事件流                 │
│ (左栏 240px) │  ─────────────────────────────────────────────────────────  │
│ [x] CPU      │  功能页：12 列栅格                                           │
│ [ ] eBPF ⋯   │  ┌───────────────┬───────────────┐                          │
│              │  │ 面板 A span=6 │ 面板 B span=6 │                          │
│ 勾选=启用     │  ├───────┬───────┴───────┬───────┤                          │
│ 点击=进入     │  │ C s=3 │ D s=6         │ E s=3 │                          │
│              │  └───────┴───────────────┴───────┘                          │
│              │  [设置面板：配置表单 / 运行统计 / 事件流]                    │
└──────────────┴─────────────────────────────────────────────────────────────┘
```

- **顶栏**：连接状态（WS 已连/断开/重连中）、全局 `health`、时间范围、主题；
- **左侧功能栏**：`/features` 列表，勾选开关与导航分离（勾选=启用/停用功能，点击=进入功能页）；
- **概览页**：健康卡、功能卡（含 sparkline 迷你趋势）、事件流；首屏默认进入；
- **功能页**：按 `ui_schema` 渲染分区与 `PanelGrid`，支持可定制布局（span/order/hidden/height）；
- **设置面板**：`FeatureSettingsSheet` 提供配置表单、统计（`step_us_ewma`、`dropped_*`、`series_count`）与最近事件。

## 4. `ui_schema` 面板协议

插件通过 `ui_schema_json` 声明它希望展示什么；前端不硬编码任何 plugin id。

```json
{
  "version": 1,
  "title": "CPU",
  "group": "System",
  "icon": "cpu",
  "order": 10,
  "summary": [
    { "metric": "cpu.usage", "labels": { "cpu": "total" }, "unit": "percent", "stat": "last", "title": "CPU usage" },
    { "metric": "system.load1", "unit": "count", "stat": "last", "title": "Load 1m" }
  ],
  "panels": [
    {
      "id": "cpu.total",
      "type": "timeseries",
      "title": "Total CPU usage",
      "span": 6,
      "unit": "percent",
      "query": { "metric": "cpu.usage", "labels": { "cpu": "total" } },
      "options": { "y_min": 0, "y_max": 100, "stack": false }
    },
    {
      "id": "cpu.per",
      "type": "heatmap",
      "title": "Per CPU usage",
      "span": 6,
      "unit": "percent",
      "query": { "metric": "cpu.usage", "group_by": ["cpu"], "exclude_labels": { "cpu": "total" } },
      "options": { "y_min": 0, "y_max": 100, "max_series": 128 }
    },
    {
      "id": "load1",
      "type": "stat",
      "title": "Load 1m",
      "span": 3,
      "unit": "count",
      "query": { "metric": "system.load1" }
    }
  ],
  "config_form": "auto"
}
```

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `version` | int | 是 | 协议版本，当前 1 |
| `panels[].id` | string | 是 | 插件内唯一；前端按 `(plugin_id, panel_id)` 做布局持久化键 |
| `panels[].type` | string | 是 | 见 §5 注册表；未知类型回落 |
| `panels[].title` | string | 是 | 面板标题，支持 i18n key（`i18n:cpu.total`） |
| `panels[].span` | int 1–12 | 是 | 栅格宽度 |
| `panels[].unit` | string | 否 | `percent` / `bytes` / `count` / `seconds` / `per_second`；影响坐标轴与格式化（`per_second` → `/s`） |
| `panels[].query.metric` | string | 是 | 指标名，支持 `*` 通配（仅 `table`/`list` 类型） |
| `panels[].query.labels` | object | 否 | 精确匹配的标签 |
| `panels[].query.group_by` | string[] | 否 | 按标签分组，生成多条 series |
| `panels[].query.exclude_labels` | object | 否 | 前端通用过滤：标签键值完全相等的 series 不入选（如 `{cpu:"total"}` 从每核热力图排除总量） |
| `panels[].options` | object | 否 | 类型专属；未知键忽略 |
| `summary[]` | array | 否 | 概览页摘要项：`{metric, labels?, unit, stat:"last"\|"max"\|"avg", title?}`；显式优先，缺省从 `stat` 面板派生，最多 4 项 |
| `config_form` | `"auto"` \| object | 否 | `auto` = 由 `config_schema_json` 生成表单；object = 自定义字段顺序/分组/帮助文本 |
| `group` / `icon` / `order` | string/string/int | 否 | 功能栏分组、图标与排序；可被 `illuminator.yaml` 的 `features:` 覆盖 |

约束：

- `ui_schema_json` 只描述**视图意图**，不包含任何可执行代码；
- 单插件最多 64 个 panel；单 panel 标题 ≤ 64 字符；schema 总大小 ≤ 64 KiB（加载校验时检查）；
- 面板数据来源只能是 `query`（按 metric 订阅），不允许写任意 URL。

## 5. `panelRegistry` 与回落策略

```ts
type PanelProps = { panel: PanelSpec; instanceId: string; timeRange: TimeRange };
type PanelComponent = React.ComponentType<PanelProps>;

const panelRegistry = new Map<string, PanelComponent>([
  ['timeseries', TimeSeriesPanel], ['heatmap', HeatmapPanel], ['stat', StatPanel],
  ['gauge', AggregatePanel], ['bar', AggregatePanel], ['pie', AggregatePanel],
  ['table', TablePanel], ['list', TablePanel], ['flamegraph', FlamegraphPanel],
]);

export function resolvePanel(type: string): PanelComponent {
  return panelRegistry.get(type) ?? JsonPanel;   // 未知类型 → 只读 JSON 回落
}
```

回落规则：

1. 未知 `type` → `JsonPanel`：只读展示 panel spec + 「此面板类型需要更新前端」提示，**不白屏、不抛错**；
2. 未知 `options` 键 → 忽略；
3. `ui_schema_json` 解析失败 → 整个插件降级为「原始 JSON」视图，插件其余功能（配置、实例管理）仍可用；
4. `version > 1` → 仍尝试渲染，只在控制台警告（向前兼容优先）。

扩展新面板类型的最小改动：`panels/` 下新增一个组件 + 在 `panelRegistry` 注册一行，不需要改后端或其他插件。

## 6. 图表分工

| 场景 | 库 | 理由 |
|------|----|------|
| 高频时序（≤ 2 000 点/图，1 Hz 刷新） | **uPlot** | Canvas 2D、包体小、每帧重绘开销低 |
| 热力图（per-CPU） | **ECharts** | 内置 `heatmap` 轴/色带 |
| 仪表 / 柱 / 饼（gauge/bar/pie） | **ECharts** | 现成图形类型，`HeatChart` 统一封装 |
| 单值卡片（stat） | 无 | 纯 React + Tailwind |
| 火焰图 | 已注册占位 | `flamegraph` 类型回落为「等待 profile 数据源」提示 |

规则：

- **同一页面不叠加两套主题**：uPlot 与 ECharts 共用一份 CSS 变量（`--chart-axis`、`--chart-grid`、`--chart-series-N`），暗色主题切换时同步重绘；
- **ECharts 按需引入**：`web/src/charts/HeatChart.tsx` 顶部用 `use([...])` 只注册实际用到的 `BarChart`/`HeatmapChart`/`PieChart`、`GridComponent`/`TooltipComponent`/`VisualMapComponent` 与 `CanvasRenderer`，不整包引入；新增图形类型时同步在该 `use([...])` 里追加；
- uPlot 实例按 panel 复用（`useRef`），数据更新走 `setData` 而非重建；
- 单图点数上限 2 000（`max_points`），超出提示用户缩短时间范围或增大 `step`；
- 所有时间轴使用 monotonic 对齐的本地时间，区间缺口用**灰底断线**（见 §7.3）。

## 7. 数据通路

### 7.1 WebSocket 连接

```ts
// ws/client.ts（示意）
class StreamClient {
  private ws: WebSocket;
  private expectedSeq = 1;
  private sessionId = 0n;

  connect() { /* 握手 → HELLO → 存 session/caps → SUBSCRIBE */ }
  onMessage(ev: MessageEvent) {
    const buf = ev.data as ArrayBuffer;
    const { type, seq, payload } = parseHeader(buf);   // 16 B 头，零拷贝 view
    if (seq !== this.expectedSeq) return this.requestResync(seq);
    this.expectedSeq = seq + 1;
    switch (type) { case 2: /* DICT */ case 3: /* DATA → worker */ case 4: /* EVENT */ }
  }
}
```

- 每次连接从序号 1 开始接收和发送。收到 `HELLO(seq=1)` 后进入实时连接状态，等全量字典终帧到达再发送首个 `SUBSCRIBE`；
- 断线重连：指数退避（0.5 s → 8 s，上限 8 s），重连后 `SUBSCRIBE(since_ns=最后可信点)`；
- 单页面只维持**一个** WS 连接，所有面板共享订阅集合（页面卸载时统一取消）；
- 订阅由 `web/src/ws/subscriptions.ts` 协调：每个 owner（功能页/概览卡）登记需求，合并去重后发送 SUBSCRIBE（整体替换语义）；`metrics=[]` 表示该实例全指标，`instance_ids=[]` 表示只要控制事件；
- 版本不匹配（帧头版本 ≠ HELLO 版本、或遇 v1/未知版本）→ 停止重试并提示刷新，不进入重连循环。

### 7.2 Web Worker 解码

```
主线程                        Worker (decode.worker.ts)
  │  transfer ArrayBuffer          │
  ├───────────────────────────────▶│ parse BatchHeader
  │                               │ for each chunk: 读 ts[] + values[]
  │                               │ 转成 Float64Array / Uint32Array
  │  {seriesId, t: Float64Array,  │
  │   v: Float64Array}  ◀─────────┤ postMessage(transfer)
  │  setData(uplot)               │
```

- 使用 `transferable` 传递 `ArrayBuffer`，**零拷贝**移交；
- Worker 持有字典并按 `generation` 过滤旧连接回调；主线程按 `(instanceId, metric, labels)` 维护独立 points（`web/src/ws/points.ts`），局部增删不清空其他 series；
- 主线程禁止解析二进制（除 16 B 头用于路由），避免 1 kHz 数据把 UI 线程打满；
- Worker 崩溃 → 主线程重建 Worker 并请求 RESYNC（不允许静默降级到主线程解析）。
- **现状**：Worker 每帧把解码结果的 `timestamps`/`values` 全量 transfer 回主线程；「只交付新增点」的增量交接仍未实现，见文末状态表。

### 7.3 缺口语义

- `seq` 不连续 → 立即 `requestResync()`，并在受影响的 panel 上标 `gap`（灰底），**不做线性插值**；
- 收到 `RESYNC` 帧 → 清空字典，下一帧按 `RESYNC` 的帧头序号加 1 接收，等字典同步完成再重新订阅；
- 实例 `paused` → 面板显示「已暂停」遮罩，保留最后 N 个点做对照；
- 实例 `failed`/`removed` → 面板变灰 + 提示，不自动删除（用户可能想看最后一次数据）。

## 8. 状态管理

| 层 | 工具 | 存什么 | 不存什么 |
|----|------|--------|----------|
| 服务端状态 | **@tanstack/react-query** | `/plugins`、`/instances`、`/operations/{id}`、`/catalog/series` | 高频数据点 |
| 客户端状态 | **zustand** | WS 连接状态、当前订阅、字典缓存、布局、时间范围、主题 | 可推导的服务端数据 |
| 高频数据 | uPlot 内部 + Worker ring buffer | 时序点 | React state（避免每秒重渲染） |

规则：

- operation 轮询：`refetchInterval: (q) => q.state.data?.state === 'pending' || 'running' ? 500 : false`；
- 收到 WS `EVENT(catalog_changed)` 或 `EVENT(instance_state)` 时 `queryClient.invalidateQueries`，**不**依赖轮询发现变更；
- 字典（DICT）只存在 zustand，不进 react-query（它不是「服务端资源」而是流式状态）。

## 9. 参数修改闭环

```
① 用户在设置面板改值（react-hook-form）
② zod 按 config_schema 校验 → 字段级错误就地显示
③ PATCH /api/v1/features/{id}
   If-Match: "rev-<revision>"
   body: { config, revision }
④ 202 + Location: /operations/{op}
   → 表单进入 "applying" 状态（禁用提交、显示进度条）
⑤ 轮询 operation（500ms）或等 WS EVENT(operation_updated)
⑥ succeeded → invalidate features/instances，清脏标记，提示"已应用 rev-N"
   failed    → 展示 error.code/message；配置保留在表单中不丢
⑦ 409/412  → 展示"配置已被他人修改"+ 当前快照，提供"以我为准覆盖"(force=1) / "重新加载"两个动作
⑧ 启用/停用：POST /features/{id}:enable（可带 config）/ :disable；停用前前端生成有界只读冻结快照
```

关键约束：

- **提交必须带 revision**：无 revision 的 PATCH 返回 409，强制客户端先读后写；
- **失败不清空表单**：用户输入是有价值的状态，失败时保留并高亮冲突字段；
- **配置表单来源唯一**：`config_schema_json` → 表单；`config_form` 只能调整分组与顺序，不能新增字段；
- 支持的字段类型：`number`（含 min/max/step）、`string`（含 pattern）、`boolean`、`enum`（`oneOf`/`enum`）、`array`（同构元素）、`object`（一层嵌套）。更复杂的结构由插件提供 `config_ui` 覆盖（可选，返回受限制的字段分组描述）。

## 10. 热插拔交互

| 事件 | 前端行为 |
|------|----------|
| 插件 `loaded` | 插件目录从「可用」移到「已加载」；若该插件有 `auto_create` 声明，提示「创建实例」 |
| 实例 `created` | 按 `ui_schema` 渲染面板，追加到栅格**尾部**；不移动用户已有面板 |
| 实例 `running` | 面板开始订阅；状态点变绿 |
| 实例 `paused` | 面板冻结 + 遮罩，保留最后数据 |
| 实例 `config` 变更 | 重新拉 `ui_schema`（可能变了 panel 集合），对比差异：新增面板追加、删除面板淡出、保留面板不重建 |
| 实例 `removed` | 面板先冻结 500 ms 再移除（避免闪烁），布局键保留 24 h 以便回滚 |
| 插件 `incompatible` | 目录灰显 + 原因 tooltip；不显示「加载」按钮 |
| 库文件被覆盖 | 目录显示「有更新」徽标，提供「卸载并重载」按钮（不自动热替换） |

布局持久化：**已实现**，键为 `il.layout.feature.<featureId>`，`version: 2`，只存 `order/span/hidden/height`；新面板（schema 里新增而布局里没有）追加到尾部；旧 `il.layout.<instanceId>`（version 1）做一次性迁移；localStorage 不可用时退回内存副本（`web/src/state/layout.ts`）。

## 11. 多插件扩展方式

新增一个监控插件时，前端需要做的事：

| 情况 | 前端改动 |
|------|----------|
| 只用已有 panel `type`（timeseries/heatmap/stat/table/list/gauge） | **零改动**。插件写 `ui_schema_json` 即可 |
| 需要新可视化（如 flamegraph、sankey） | 在 `panels/` 新增组件 + `panelRegistry` 注册；插件 `ui_schema` 里用新 `type` |
| 需要自定义配置表单布局 | 插件提供 `config_form` 的分组描述；仍不需要前端代码 |
| 需要完全自定义交互 | 一期不支持（无 ESM 视图插件）；二期评估 |

## 12. 前端测试

| 层 | 工具 | 覆盖 |
|----|------|------|
| 单元 | vitest | 帧解析（v1/v2 fixture、16 B 头、chunk 解码）、seq 缺口、订阅协调、points 归属隔离、feature 幂等/失败、schema→表单映射、布局迁移 |
| 组件 | @testing-library/react + jsdom + user-event | `panelRegistry` 回落、错误态与空态、勾选开关、配置表单校验提示 |
| 端到端 | Playwright（未接入） | 规划：加载功能 → 曲线出现 → 改配置 → 面板更新；当前用真实服务端 + REST/WS 脚本替代 |

> 前端测试在 CI 的 `frontend` job 中运行（`pnpm test`），见 [06-engineering.md](06-engineering.md)。当前 11 个测试文件（用例约 50 个）。

## 13. 未覆盖与待验证

- **V2（待验证）**：`genrule` + `pnpm` 在 Bazel sandbox 内的网络与缓存行为。
- 未覆盖：i18n（`title` 已预留 `i18n:` 前缀，未实现翻译表）。
- 未覆盖：无障碍（键盘导航、屏幕阅读器）——一期只保证对比度与焦点可见。
- 未覆盖：多人协作与布局同步（localStorage 单机）。
- 未覆盖：ECharts 按需引入的产物体积优化——**已按需引入**（见 §6），产物体积未测量。

## 实现状态（2026-11-28）

> 口径：前端在 `web/` 独立构建（`pnpm build` = `tsc --noEmit` + `vite build`），测试 `vitest run`（11 个文件、约 50 个用例）。已与真实服务端做过联调（enable → 采样 → PATCH → disable），浏览器自动化尚未接入。

### 已实现

| 文档章节 | 实现 | 位置 |
|----------|------|------|
| §2 目录与构建 | pnpm 独立构建、`vite.config.ts` 代理 `/api` 到 `127.0.0.1:8090`、Tailwind v4 经 `@tailwindcss/vite` | `web/package.json`、`web/vite.config.ts`、`web/BUILD` |
| §3 布局 | AppShell + TopBar + FeatureSidebar（勾选与导航分离）+ OverviewPage（健康/功能卡/迷你趋势/事件）+ FeaturePage + FeatureSettingsSheet | `web/src/app/AppShell.tsx`、`FeatureSidebar.tsx`、`OverviewPage.tsx`、`FeaturePage.tsx`、`FeatureSettingsSheet.tsx` |
| §4 `ui_schema` 协议 | `normalizeUiSchema` 校验 panels/span/query；`summary` 解析；`per_second` 单位；`query.exclude_labels` 过滤 | `web/src/panels/model.ts`、`web/src/api/types.ts`、`web/src/lib/utils.ts` |
| §5 注册表与回落 | `panelRegistry`（Map）覆盖 timeseries/heatmap/stat/gauge/bar/pie/table/list/flamegraph；未知类型回落 `JsonPanel`；`PanelBoundary` 隔离面板异常 | `web/src/panels/registry.tsx`、`PanelBoundary.tsx` |
| §6 图表分工 | uPlot 时序/迷你趋势；ECharts 热力/仪表/柱/饼，按需 `use([...])` | `web/src/charts/TimeChart.tsx`、`HeatChart.tsx` |
| §7.1 连接与订阅 | 16 B 头解析、seq 期望、RESYNC、版本不匹配终止重试；`subscriptions.ts` 合并去重 | `web/src/ws/client.ts`、`sequence.ts`、`subscriptions.ts` |
| §7.2 Worker 解码 | 二进制在 Worker 解码并 transfer；按 generation 过滤旧回调 | `web/src/workers/decode.worker.ts`、`web/src/ws/protocol.ts` |
| §7.3 隔离与缺口 | 按 `(instanceId, metric, labels)` 隔离 points，局部增删不清空；gap 区间不插值 | `web/src/ws/points.ts`、`web/src/panels/model.ts` |
| §8 状态管理 | zustand 存连接态/字典/布局/时间/主题；react-query 管 `/features`、`/instances`、`/operations` | `web/src/state/view.ts`、`web/src/app/queries.ts` |
| §9 配置闭环 | 表单（react-hook-form + zod）→ `PATCH /features/{id}`（If-Match + revision）→ operation 轮询；409/412 提供重新加载/强制覆盖 | `web/src/forms/*`、`web/src/app/featureActions.ts`、`web/src/app/operation.tsx` |
| §10 布局持久化 | `il.layout.feature.<featureId>`、version 2、`order/span/hidden/height`、v1→v2 一次性迁移、localStorage 不可用退回内存 | `web/src/state/layout.ts` |
| §12 测试 | 11 个测试文件、约 50 个用例；RTL + jsdom + user-event 组件测试 | `web/src/tests/*` |

### 未实现 / 未覆盖

| 条目 | 归属 | 说明 |
|------|------|------|
| Worker 增量交接（§7.2） | 待优化 | 每帧仍把解码后的 `timestamps`/`values` 全量 transfer；点数很大时可改为「只交付新增点」 |
| `ui_schema` 总大小 ≤ 64 KiB 校验（§4） | 未实现 | 前端只校验 `panels` 数量（≤ 64）与字段形状，没有字节上限检查 |
| Playwright 浏览器自动化 | 未接入 | 容器字体环境阻塞；当前用真实服务端的 REST/WS 脚本验证闭环 |
| i18n、无障碍 | 一期非目标 | `title` 预留 `i18n:` 前缀但无翻译表；只保证对比度与焦点可见 |
| ECharts 产物体积测量 | 未测 | 已按需引入，未记录基线 |
| 跨 run 历史与冻结快照的持久化 | 一期非目标 | 停用前的冻结快照是会话内有界内存，刷新丢失；服务端不保留跨 run 历史 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| UI 基元来源 | 早期文档写「手写 primitives，不引入 shadcn/Radix」 | 已改为 shadcn 风格组件源码 + `radix-ui@1.8.1`（Tailwind v4、cva/clsx/tailwind-merge/lucide-react） | 文档已改（文件头） |
| 布局键 | 早期按 `instanceId` | 稳定 `featureId` 键 + version 2 + v1 迁移 | 文档已改（§10） |
| 实例状态点 | §3 写 running/paused/failed/stalled | 前端状态点还含 `creating/removed`；它们不是 `InstanceState` 取值，只是 UI 过渡态 | 01 §8 口径不变；前端内部映射 |
| `stream_id` 来源 | 早期要求前端从数字 id 回退解析 | 现在只从 `GET /instances` 的 `stream_id` 取；DICT 条目带 `instance_id`，不再猜测 | 文档已按实现记录 |
