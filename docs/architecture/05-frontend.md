# 05 · 前端

> 读者：实现 `web/` 的前端工程师、写插件 `ui_schema_json` 的插件作者。
> 前置：[03-data-model.md](03-data-model.md)（WS 帧与字典）、[04-control-plane.md](04-control-plane.md)（REST 与 operation）。
> 技术栈：React 18 + Vite + TypeScript + Tailwind v4；图表 uPlot + ECharts；状态 zustand + @tanstack/react-query。
> UI 基元为**手写实现**（`web/src/components/ui/primitives.tsx`），不引入 shadcn/ui、Radix 等运行时组件依赖。

## 1. 设计目标

| 目标 | 手段 |
|------|------|
| 插件持续新增不需改前端代码 | 面板由 `ui_schema_json` 声明，`panelRegistry` 按 `type` 分发 |
| 旧前端打开新插件不白屏 | 未知 `type` 回落为 `JsonPanel`（只读展示），不抛错 |
| 高频曲线不卡主线程 | 二进制解码在 Web Worker，主线程只做渲染 |
| 布局可扩展且不覆盖用户手工调整 | 新面板追加到栅格尾部；用户布局存 localStorage（**持久化未实现**，当前为内存态） |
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
    ├── app/                 # 路由、布局壳、主题
    ├── api/                 # REST 客户端、类型定义（由 OpenAPI-ish 手写维护）
    ├── ws/                  # 连接、帧解析调度、重连
    ├── workers/             # decode.worker.ts（二进制解码）
    ├── state/               # zustand stores
    ├── panels/              # panelRegistry + 各类型面板实现
    ├── charts/              # uPlot 与 ECharts 封装
    ├── forms/               # schema → 表单（react-hook-form + zod）
    └── components/ui/       # 手写 UI 基元（primitives.tsx），无 shadcn/Radix 依赖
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

> **待验证 V2**：`genrule` 内 `pnpm install` 需要网络，Bazel sandbox 默认禁网，需 `tags = ["no-sandbox", "requires-network"]`；容器内 registry 与 pnpm store 缓存的可重复性尚未实测，M0 做 spike。

## 3. 布局

```
┌────────────────────────────────────────────────────────────────────────────┐
│ 顶栏：logo · 全局状态徽标(●ok/●degraded/●down) · 实例选择 · 时间范围 · 主题 │
├──────────────┬─────────────────────────────────────────────────────────────┤
│ 插件目录      │  主区：12 列栅格                                             │
│ (左栏 240px) │  ┌───────────────┬───────────────┐                          │
│              │  │ 面板 A span=6 │ 面板 B span=6 │                          │
│ ▸ 已加载      │  ├───────┬───────┴───────┬───────┤                          │
│   cpu_proc ● │  │ C s=3 │ D s=6         │ E s=3 │                          │
│   cpu_ebpf ○ │  └───────┴───────────────┴───────┘                          │
│ ▸ 可用        │                                                             │
│ ▸ 不兼容(1)   │  [实例详情抽屉：配置表单 / 运行统计 / 事件流]                │
│ ▸ 失败(1)     │                                                             │
└──────────────┴─────────────────────────────────────────────────────────────┘
```

- **顶栏**：连接状态（WS 已连/断开/重连中）、全局 `health`、当前实例过滤、全局时间范围（默认最近 10 分钟）；
- **插件目录**：按 §6 的四态分组；点击条目 → 展开该插件的实例列表；实例行显示状态点（running/paused/failed/stalled）；
- **主区**：12 列栅格，`span` 取值 1–12；移动端（< 768px）退化为单列，`span` 被忽略；
- **抽屉**：实例详情含配置表单、统计（`step_us_ewma`、`dropped_*`、`series_count`）、最近事件。

## 4. `ui_schema` 面板协议

插件通过 `ui_schema_json` 声明它希望展示什么；前端不硬编码任何 plugin id。

```json
{
  "version": 1,
  "title": "CPU",
  "panels": [
    {
      "id": "cpu.total",
      "type": "timeseries",
      "title": "CPU 总占用",
      "span": 6,
      "unit": "percent",
      "query": { "metric": "cpu.usage", "labels": { "cpu": "total" } },
      "options": { "y_min": 0, "y_max": 100, "stack": false }
    },
    {
      "id": "cpu.per",
      "type": "heatmap",
      "title": "每核占用",
      "span": 6,
      "query": { "metric": "cpu.usage", "group_by": ["cpu"] },
      "options": { "max_series": 128 }
    },
    {
      "id": "cpu.load",
      "type": "stat",
      "title": "Load 1m",
      "span": 3,
      "query": { "metric": "system.load1" }
    },
    {
      "id": "cpu.raw",
      "type": "table",
      "title": "原始指标",
      "span": 3,
      "query": { "metric": "*" }
    }
  ],
  "config_form": "auto",
  "order": 10
}
```

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| `version` | int | 是 | 协议版本，当前 1 |
| `panels[].id` | string | 是 | 插件内唯一；前端按 `(plugin_id, panel_id)` 做布局持久化键 |
| `panels[].type` | string | 是 | 见 §5 注册表；未知类型回落 |
| `panels[].title` | string | 是 | 面板标题，支持 i18n key（`i18n:cpu.total`） |
| `panels[].span` | int 1–12 | 是 | 栅格宽度 |
| `panels[].unit` | string | 否 | `percent` / `bytes` / `count` / `seconds`；影响坐标轴与格式化 |
| `panels[].query.metric` | string | 是 | 指标名，支持 `*` 通配（仅 `table`/`list` 类型） |
| `panels[].query.labels` | object | 否 | 精确匹配的标签 |
| `panels[].query.group_by` | string[] | 否 | 按标签分组，生成多条 series |
| `panels[].options` | object | 否 | 类型专属；未知键忽略 |
| `config_form` | `"auto"` \| object | 否 | `auto` = 由 `config_schema_json` 生成表单；object = 自定义字段顺序/分组/帮助文本 |
| `order` | int | 否 | 插件目录中的排序权重，默认 100 |

约束：

- `ui_schema_json` 只描述**视图意图**，不包含任何可执行代码；
- 单插件最多 64 个 panel；单 panel 标题 ≤ 64 字符；schema 总大小 ≤ 64 KiB（加载校验时检查）；
- 面板数据来源只能是 `query`（按 metric 订阅），不允许写任意 URL。

## 5. `panelRegistry` 与回落策略

```ts
type PanelProps = { panel: PanelSpec; instanceId: string; timeRange: TimeRange };
type PanelComponent = React.ComponentType<PanelProps>;

const panelRegistry: Record<string, PanelComponent> = {
  timeseries: TimeSeriesPanel,
  heatmap:    HeatmapPanel,
  stat:       StatPanel,
  table:      TablePanel,
  list:       ListPanel,
  gauge:      StatPanel,      // 别名
};

export function resolvePanel(type: string): PanelComponent {
  return panelRegistry[type] ?? JsonPanel;   // 未知类型 → 只读 JSON 回落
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
| 高频时序（≤ 2 000 点/图，1 Hz 刷新） | **uPlot** | Canvas 2D、包体 ~40 KB、每帧重绘开销低 |
| 热力图（per-CPU） | **ECharts** | 内置 `heatmap` 轴/色带，uPlot 需手写 |
| 聚合视图、饼/柱/统计分布 | **ECharts** | 现成图形类型 |
| 单值卡片（stat） | 无 | 纯 React + Tailwind |
| 火焰图（二期） | ECharts 或自绘 Canvas | 一期不做 |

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
  private expectedSeq = 0;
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

- 断线重连：指数退避（0.5 s → 8 s，上限 8 s），重连后 `SUBSCRIBE(since_ns=最后可信点)`；
- 单页面只维持**一个** WS 连接，所有面板共享订阅集合（页面卸载时统一取消）；
- 订阅按 `(instance, metric, cadence)` 聚合去重，避免同一指标被多个面板重复订阅。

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
- **（设计目标，当前未实现）** Worker 内维护 `Map<seriesId, RingBuffer>`、主线程只拿到「新增点」：现状是 Worker 里有 600 点环形缓冲（`web/src/workers/decode.worker.ts:13-30`）但**只写不读**，每帧仍把整帧 `message` 连同全部 chunk 的 `timestamps`/`values` 全量 transfer 回主线程。要做成增量交接，需要 Worker 输出改为「每 series 的新增点」并让主线程按 series 合并；
- 主线程禁止解析二进制（除 16 B 头用于路由），避免 1 kHz 数据把 UI 线程打满；
- Worker 崩溃 → 主线程重建 Worker 并请求 RESYNC（不允许静默降级到主线程解析）。

### 7.3 缺口语义

- `seq` 不连续 → 立即 `requestResync()`，并在受影响的 panel 上标 `gap`（灰底），**不做线性插值**；
- 收到 `RESYNC` 帧 → 清空该实例的未提交缓冲，重置 `expectedSeq = last_good_seq`；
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
① 用户在表单改值（react-hook-form）
② zod 按 config_schema 校验 → 字段级错误就地显示
③ PATCH /instances/{id}
   If-Match: "rev-<applied_revision>"
   body: { config, revision }
④ 202 + Location: /operations/{op}
   → 表单进入 "applying" 状态（禁用提交、显示进度条）
⑤ 轮询 operation（500ms）或等 WS EVENT(operation_updated)
⑥ succeeded → invalidate instances，清脏标记，提示"已应用 rev-N"
   failed    → 展示 error.code/message；配置保留在表单中不丢
⑦ 409/412  → 展示"配置已被他人修改"+ diff，提供"以我为准覆盖"(force) / "重新加载"两个动作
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

布局持久化：**当前为内存态（未实现写入 `localStorage`）**。设计目标是 `localStorage["il.layout.<instanceId>"] = {panels: [{id, span, order}], version}`；新面板（schema 里新增而布局里没有）追加到尾部；schema 里删除但布局里存在的，标记为 orphan 并在下次清理时移除。现状：布局只在 zustand store 里（`web/src/state/view.ts`），刷新页面即丢失。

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
| 单元 | vitest | 帧解析（16 B 头、chunk 解码）、seq 缺口检测、schema→表单映射、布局合并 |
| 组件 | @testing-library/react（**未安装**） | `panelRegistry` 回落、错误态与空态、配置表单校验提示 |
| 组件（现状） | `react-dom/server` 的 `renderToStaticMarkup` | 仅做静态渲染断言（`web/src/tests/registry.test.tsx`）；交互、事件、异步状态都覆盖不到 |
| 端到端 | Playwright（可选，M5） | 加载插件 → 创建实例 → 曲线出现 → 改配置 → 面板更新 |

> 前端测试在 CI 的 `frontend` job 中运行（`pnpm test`），见 [06-engineering.md](06-engineering.md)。

## 13. 未覆盖与待验证

- **V2（待验证）**：`genrule` + `pnpm` 在 Bazel sandbox 内的网络与缓存行为。
- 未覆盖：i18n（`title` 已预留 `i18n:` 前缀，未实现翻译表）。
- 未覆盖：无障碍（键盘导航、屏幕阅读器）——一期只保证对比度与焦点可见。
- 未覆盖：多人协作与布局同步（localStorage 单机）。
- 未覆盖：ECharts 按需引入的产物体积优化——**已按需引入**（见 §6），产物体积未测量。

## 实现状态（2026-11-26）

> 口径：前端在 `web/` 独立构建（`pnpm build` = `tsc --noEmit` + `vite build`），测试 `vitest run`，6 个测试文件。后端（`src/server`）不存在，因此所有 REST/WS 交互都只在 `VITE_MOCK` 假数据或 mock 流上验证过，**没有与真实服务端联调**。

### 已实现

| 文档章节 | 实现 | 位置 |
|----------|------|------|
| §2 目录与构建 | `pnpm` 独立构建、`vite.config.ts` 代理 `/api` 到 `127.0.0.1:8090`、Tailwind v4 经 `@tailwindcss/vite` | `web/package.json`、`web/vite.config.ts`、`web/BUILD`（`:dist` genrule） |
| §3 布局 | 顶栏 + 左栏插件目录 + 12 列栅格主区 + 实例抽屉 | `web/src/app/Layout.tsx`、`web/src/app/Dashboard.tsx`、`web/src/app/drawers.tsx` |
| §4 `ui_schema` 协议 | `normalizeUiSchema` 校验：`version` 整数、`panels` 数组 ≤ 64、`id` 唯一、`span` 1–12、`query.metric` 必填；`version > 1` 仅告警 | `web/src/panels/model.ts:7-24` |
| §5 注册表与回落 | `resolvePanel` 未知类型回落 `JsonPanel`；`stat`/`gauge` 共用同一组件 | `web/src/panels/registry.tsx` |
| §6 图表分工 | uPlot 走高时序、ECharts 走热力图/柱/饼；图表组件 `lazy()` 按需加载 | `web/src/charts/TimeChart.tsx`、`web/src/charts/HeatChart.tsx` |
| §7.1 连接 | 16 B 帧头解析、`seq` 期望值跟踪、RESYNC 处理 | `web/src/ws/client.ts`、`web/src/ws/sequence.ts` |
| §7.2 Worker 解码 | 帧解码在 Worker，二进制经 transferable 移交 | `web/src/workers/decode.worker.ts`、`web/src/ws/protocol.ts` |
| §7.3 缺口语义 | gap 区间不插值，图表按 `null` 断线 | `web/src/panels/model.ts`（`aligned`） |
| §8 状态管理 | zustand 存连接态/字典/布局/时间范围/主题；react-query 管 `/plugins`、`/instances`、`/operations` | `web/src/state/view.ts`、`web/src/app/queries.ts` |
| §9 配置表单 | `config_schema` → 表单（react-hook-form + zod），字段级校验 | `web/src/forms/ConfigForm.tsx`、`web/src/forms/schema.ts` |
| §12 单测 | 6 个测试文件：协议解析、序列、schema、registry 回落、api、mock 流 | `web/src/tests/*.test.ts(x)` |

### 未实现

| 条目 | 归属 | 阻塞原因 |
|------|------|----------|
| 布局写入 `localStorage`（§1、§10） | 待 M5 | 全仓无 `localStorage` 使用；布局只在 zustand 内存态，刷新即丢 |
| Worker 增量交接（§7.2「主线程只拿到新增点」） | 待 M5 | Worker 内 ring 只写不读，每帧全量 transfer；见 §7.2 标注 |
| `ui_schema` 总大小 ≤ 64 KiB 校验（§4 约束） | 待 M4/M5 | 前端只校验 `panels` 数量与字段形状，没有字节上限检查；宿主侧解析器（`src/plugin/schema.cc`）也只校验 JSON 合法性与 metric 解析 |
| 组件交互测试（§12） | 待 M5 | 未安装 `@testing-library/react`；现有组件测试用 `renderToStaticMarkup` 只做静态断言 |
| Playwright 端到端 | 待 M5 | 需要真实服务端，`src/server` 不存在 |
| i18n、无障碍 | 一期非目标 | 见 §13 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| UI 基元来源 | 原写「shadcn/ui 生成组件」 | 手写 `Button`/`Input`/`Card`/`Badge`/`Status`，只依赖原生元素与 CSS 类，无 Radix/shadcn 运行时依赖 | 文档已改；无需代码收口 |
| Tailwind 配置 | 原写有 `tailwind.config.ts` | Tailwind v4 CSS-first：`@import "tailwindcss"` + `:root` 变量，无配置文件 | 文档已改 |
| ECharts 引入 | 原写「整包引入，M5 再拆」 | 已用 `use([...])` 按需注册图表/组件/渲染器 | 文档已改 |
| `Instance` 的 `stream_id` | 原 REST 契约未定义该字段 | 前端类型里已有可选 `stream_id`，缺省时回退解析数字 ID；后端字段定义见 04 §5.2 | server 层按 04 §5.2 实现 |
| 实例状态点 | §3 写「running/paused/failed/stalled」 | 前端 `instanceStatus` 表有 6 种：running/paused/failed/stalled/creating/removed | 文档与 01 §8 的实例态口径需对齐（stalled/creating/removed 不是 `InstanceState` 取值） |
