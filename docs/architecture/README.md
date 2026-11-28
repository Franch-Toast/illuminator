# illuminator 架构设计（v1，2026-11-26）

> 读者：实现 illuminator 的 C++ / 前端工程师、架构评审者、后续维护者。
> 前置：熟悉 Linux 系统编程（epoll/timerfd/dlopen）、C ABI、Bazel bzlmod、React。
> 状态：一期 demo 已落地——`src/{abi,core,data,plugin,server,cli,testkit}`、`src/plugins/cpu_proc`、`build/plugin.bzl` 与 `web/` 均有实现；`cpu_ebpf`、`--persist`、浏览器自动化 E2E 等未实现。每篇文档末尾的「实现状态（2026-11-28）」小节是当前唯一准确的口径。文中标「待验证」的条目仍需实测确认。

## 1. 问题陈述

旧版 illuminator 是一套 15 万行量级的车端性能采集程序，存在四个结构性缺陷，无法通过局部修补解决：

| 缺陷 | 具体表现 | 后果 |
|------|----------|------|
| 插件边界不是 ABI | `pipeline_api.h` 用 `extern "C"` 导出，但工厂返回 `Pipeline*`（C++ 对象）；版本号要求完全相等 | 编译器/标准库版本一变就不可加载，无法演进 |
| 数据模型是行式变体 | `DataBatch` 每条记录一个 `std::variant` + `unordered_map<string_view, FieldValue>` | 每点一次哈希 + 一次分配，热路径不可接受 |
| 没有控制面与数据面 | 无 HTTP / WebSocket / UI，配置只能改文件重启 | 无法运行时观察与调参 |
| 执行模型与业务耦合 | Pipeline 子类既描述业务又隐含执行假设 | 新增监控项要改核心，插件化名不副实 |

因此本轮**推倒重写**：旧 `src/` 与 `docs/` 已删除，仅保留 git 历史作参考。新工程在分支 `architecture_optimize` 上从零建立。

## 2. 目标与非目标

### 2.1 目标（一期必须达成）

1. **Linux 优先、跨平台可移植**：平台相关代码集中在 `src/core/platform/posix`，其余通过接口访问；非 Linux 平台提供返回 `kUnimplemented` 的桩实现，保证接口先行。
2. **插件化监控组件**：同进程、版本化纯 C99 ABI 的 `.so`，只需新增一个目录 + 一个 BUILD 目标即可接入新的监控项。
3. **热插拔**：实例级装载/卸载/重配在运行中完成；库级卸载按 `unload_policy` 决定是否真正 `dlclose`。
4. **调度内核可控**：固定线程数、与插件数量解耦；每实例单在途、轮转公平、协作式预算、错过 tick 合并；慢插件不形成无界积压。
5. **自带前后端**：REST 控制面 + WebSocket 二进制数据面；`/features` 是用户入口，前端按插件声明的 `ui_schema` 动态渲染面板，布局支持插件持续新增。
6. **现代工程标准**：Bazel 7.6.1 + bzlmod、C++17、四层测试、CI 五个 job（`build-test`/`sanitizers`/`lint`/`deps-policy`/`frontend`，eBPF 与发布为独立工作流）、clang-format/clang-tidy、ASAN/TSAN 回归。

### 2.2 非目标（一期明确不做）

| 不做 | 原因 | 预留方式 |
|------|------|----------|
| L3 持久化（`.ilr`/SQLite 落盘） | 一期价值低、格式未定 | 保留 sink 插件 kind 与 `IL_KIND_SINK` 枚举位 |
| 前端 ESM 视图插件热挂载 | 需要同源版本约束与沙箱设计，超出「布局可扩展」的最小要求 | `panelRegistry` + 未知 type 回落，二期再引入 ESM 包 |
| 火焰图 / 栈采样可视化 | 需要 `profile` 类型的完整符号化链路 | ABI 已有 `IL_CAP_PROFILE`、数据模型已有 profile 编码 |
| 进程隔离 / 崩溃隔离 | 同进程 ABI 解决的是 ABI 与所有权边界，不是故障隔离 | ABI 全部 POD、batch 是自描述字节流，可原样搬到子进程 + 共享内存 ring |
| 插件间依赖解析、通用 DAG 编排 | 一期只有 source 类插件 | `kind` 字段与 Catalog 索引已按 (id, abi_major, version) 设计 |
| 多 Reactor 分片 | 实例数 < 1000 时单 Reactor 足够（待验证） | `ReactorPool` 接口预留，实现先用单实例 |
| 时间轮定时器 | 最小堆代码量小、易测 | `TimerService` 接口与实现解耦 |

## 3. 设计原则（硬不变量）

以下 8 条是评审与 CI 的否决项，详细来源见各专题文档：

1. `src/abi` 不包含任何 STL 容器、不 include 项目内其他目录、不抛异常、不分配。
2. 插件只允许依赖 `//src/abi`；出现其他 deps 由 Bazel visibility + 依赖白名单脚本拒绝。
3. 同一插件实例任何时刻最多一个在途 `step()`，由调度器保证，不靠插件加锁。
4. Reactor 线程只做 O(1) 通知与入队，不做阻塞 syscall、不做堆分配。
5. 跨线程可见状态只经 `std::atomic` 或 `shared_ptr` 不可变快照交换；数据面不持有管理层互斥量。
6. 控制消息（状态变更、字典、RESYNC、PING/PONG）永不被丢弃策略淘汰；数据帧可丢，但必须计数。
7. 所有丢弃点都有 `dropped_*` 计数器，并经 REST 快照与 WS EVENT 上报。
8. 插件到宿主的唯一数据通道是宿主提供的 batch arena；插件不向宿主 `malloc`，宿主不向插件 `free`。

## 4. 模块总览

### 4.1 分层

```
┌──────────────────────────────────────────────────────────────────────────┐
│ cli            illuminator serve / ctl                                   │
├──────────────────────────────────────────────────────────────────────────┤
│ server         REST(Beast) · WS 二进制帧 · 查询引擎 · operation manager  │
├──────────────────────────────────────────────────────────────────────────┤
│ plugin         Catalog · Loader(dlopen/dlclose) · Lifecycle · HostServices│
├──────────────────────────────────────────────────────────────────────────┤
│ data           SeriesRegistry · BatchBuilder · Aggregator · Retention     │
│                Downsampler · Codec                                       │
├──────────────────────────────────────────────────────────────────────────┤
│ core           Reactor · TimerService · Scheduler · Pools · Clock         │
│                Budget · Backpressure · Watchdog · Status · Logging        │
├──────────────────────────────────────────────────────────────────────────┤
│ abi            POD 结构体 · 版本 · 错误码 · 能力位（零依赖，纯 C99）      │
└──────────────────────────────────────────────────────────────────────────┘
                     ▲ 插件 .so 只依赖 abi，不依赖以上任何一层
```

依赖严格单向：`abi ← core ← data ← plugin ← server ← cli`；`plugins/*` 只依赖 `abi`；`testkit` 可依赖 `abi/core/data` 但不被生产目标依赖。

### 4.2 数据流

```
                 ┌──────────── 控制面 (HTTP/1.1) ────────────┐
                 │ POST /instances  PATCH /instances/{id}    │
                 │ GET  /metrics    GET /catalog/series      │
                 └──────────────────┬────────────────────────┘
                                    │ (server 线程)
                                    ▼
                        ┌───────────────────────┐
      inotify ─────────▶│  Management (1 线程)  │  Catalog / Lifecycle / Op
      (插件目录)         └───────┬───────────────┘
                                 │ create/configure/start/stop/destroy
                                 │ (独占调用，带 in_flight 屏障)
                                 ▼
   ┌───────────┐  timerfd    ┌──────────┐   ready band    ┌──────────────┐
   │  Reactor  │────────────▶│Scheduler │────────────────▶│ compute pool │
   │  (1 线程) │  到期合并    │ 每实例   │                 │  N 线程      │
   │ epoll+efd │  eventfd    │ 单在途   │────────────────▶│ blocking pool│
   └───────────┘◀────────────└──────────┘  预算/背压信号   │  M 线程      │
        ▲                                                 └──────┬───────┘
        │ post(Cb*)                                              │ step() 写 arena
        │                                                        ▼
        │                                          ┌──────────────────────────┐
        │                                          │ BatchBuilder (host slab) │
        │                                          │ commit → 拥有权转移      │
        │                                          └──────────┬───────────────┘
        │                                                     ▼
        │                                          ┌──────────────────────────┐
        │                                          │ SeriesRegistry / L1      │
        │                                          │ Aggregator / Retention   │
        │                                          └──────────┬───────────────┘
        │                                                     ▼
        │                                          ┌──────────────────────────┐
        └──────────────────────────────────────────│ 每连接有界发送队列       │
                    wakeup / 订阅注册               │ 每连接 asio strand       │
                                                   └──────────┬───────────────┘
                                                              ▼
                                                   浏览器 (React + Worker)
```

### 4.3 线程草图（默认配置，9 个线程，与插件数量无关）

```
Reactor ─┬─ timerfd 到期 ──▶ Scheduler.enqueue(instance, DEADLINE)
         ├─ eventfd post  ──▶ 执行投递的回调（O(1)）
         └─ inotify       ──▶ Catalog.rescan()（去抖 500ms）
compute pool  ──▶ il_plugin_v1::step()（非 blocking）→ arena → commit
blocking pool ──▶ il_plugin_v1::step()（IL_CAP_BLOCKING_STEP）
server (2)    ──▶ HTTP 解析/路由；WS 连接各自一个 strand + 单 async_write
management (1)──▶ create/configure/start/stop/destroy、operation 推进
timing (1)    ──▶ TimerService::DispatchDue + watchdog 原子槽
L1 (1)        ──▶ Aggregator::consume（单写者）→ 字典增量 → Hub::publish
```

默认线程数 = Reactor 1 + compute 2 + blocking 2 + server 2 + management 1 + timing 1 + L1 1 = **9**。WS 连接不占独立线程：每连接一个 asio strand，同一时刻只有一个在途 `async_write`（见 [01 §2](01-runtime.md) 与 [07 ADR-016](07-decisions.md)）。

车道划分与理由见 [01-runtime.md](01-runtime.md) 与 [07-decisions.md](07-decisions.md) 的 ADR-005。

## 5. 目录结构

```
/sandbox/illuminator/
├── MODULE.bazel              # bzlmod：boost.beast/asio、nlohmann_json、yaml-cpp、spdlog
├── .bazelrc                  # 已有 asan/tsan/ebpf config，本期扩展
├── src/
│   ├── abi/                  # 纯 C99：il_plugin.h（错误码 il_plugin.h:21-33 内联）；零依赖，public
│   ├── core/                 # reactor、timer、scheduler、pools、budget、backpressure、watchdog
│   │   ├── platform/posix/   # epoll/timerfd/eventfd、/proc 访问、dlopen 封装
│   │   └── platform/null/    # 非 Linux 桩：返回 kUnimplemented
│   ├── data/                 # series registry、batch builder、aggregator、retention、downsampler、codec
│   ├── plugin/               # catalog、loader（dlopen/dlclose 策略）、lifecycle、host services
│   ├── server/               # http（Beast 适配）、router、ws（frames/hub/session）、op、query、web assets
│   ├── plugins/
│   │   ├── cpu_proc/         # /proc/stat 采样插件 → cpu_proc.so（C11）
│   │   └── cpu_ebpf/         # 二期：eBPF ring 采样插件（一期不做）
│   ├── cli/                  # illuminator 可执行文件（serve/check/ctl/version）、运行时接线、扫描、runner
│   └── testkit/              # FakeHost、ManualClock、ScriptedReactor、fixture 插件
├── web/                      # React + Vite + Tailwind v4 + shadcn/ui 风格组件 + Radix（pnpm 独立构建）
│   ├── src/
│   ├── package.json
│   ├── pnpm-lock.yaml
│   └── vite.config.ts
├── build/plugin.bzl          # plugin_so 宏（.gitignore 用 /build/* + !/build/plugin.bzl 保留）
├── docs/architecture/        # 本目录
└── illuminator.yaml.example
```

## 6. 关键决策索引

| 编号 | 决策 | 详述 |
|------|------|------|
| ABI-1 | 纯 C99 ABI，唯一导出 `il_plugin_entry()`，`struct_size` + `abi_major/minor` 协商 | [02-plugin-abi.md](02-plugin-abi.md) |
| RT-1 | 单 Reactor（epoll + timerfd + eventfd）+ 固定有界池 | [01-runtime.md](01-runtime.md) |
| RT-2 | 四类车道：Reactor / compute（含 blocking 子池）/ server / management；另加 timing 与 L1 两个专用线程 | [01-runtime.md](01-runtime.md) |
| RT-3 | timerfd + 用户态最小堆，`CLOCK_MONOTONIC`，默认 `fire_once` | [01-runtime.md](01-runtime.md) |
| RT-4 | 协作式预算 300 µs / 64 KiB，保留 `IL_STEP_MORE` 但不实现多 turn 续跑 | [01-runtime.md](01-runtime.md) |
| DM-1 | series 字典 + 类型化列式 payload，内存布局与线缆同构 | [03-data-model.md](03-data-model.md) |
| DM-2 | L0 采样 / L1 core 聚合 / L2 查询降采样 / L3 持久化（一期空） | [03-data-model.md](03-data-model.md) |
| CP-1 | REST 变更类 202 + Location + Idempotency-Key；If-Match 双版本（desired/applied） | [04-control-plane.md](04-control-plane.md) |
| CP-2 | WS 16 B 帧头，seq 单调，慢订阅者丢最旧 DATA 并置 RESYNC | [03-data-model.md](03-data-model.md) / [04-control-plane.md](04-control-plane.md) |
| CP-3 | `/features` 是用户入口：一期 `feature.id == plugin_id`，enable/disable 映射到实例 create/destroy | [04-control-plane.md](04-control-plane.md) |
| PL-1 | 卸载策略 `auto`：引用计数归零 + 5 s 宽限 + in-flight==0 才真 `dlclose`，失败降级 quarantine | [02-plugin-abi.md](02-plugin-abi.md) |
| SV-1 | Boost.Beast + asio（BCR 1.90.0），单 io_context，自管每连接有界写队列；每连接一个 strand + 单在途 `async_write` | [04-control-plane.md](04-control-plane.md) |
| FE-1 | pnpm 独立构建 + Bazel genrule 打包 dist 嵌入二进制，不引入 aspect_rules_js | [05-frontend.md](05-frontend.md) / [06-engineering.md](06-engineering.md) |
| SC-1 | 一期范围：核心运行时 + ABI + 数据模型 + REST/WS + React 前端 + 两个 CPU 插件 + 四层测试 + CI | 本文 §2.2 |

决策的完整 ADR（背景、备选、理由、影响、状态）见 [07-decisions.md](07-decisions.md)。

## 7. 阅读顺序

1. 本文（全局图景）
2. [01-runtime.md](01-runtime.md) — 线程、定时器、调度、预算、背压、状态机
3. [02-plugin-abi.md](02-plugin-abi.md) — 写插件前必读；含完整头文件与 conformance 清单
4. [03-data-model.md](03-data-model.md) — 数据编码与 WS 协议
5. [04-control-plane.md](04-control-plane.md) — REST 资源与并发语义
6. [05-frontend.md](05-frontend.md) — 前端布局、面板协议、数据解码
7. [06-engineering.md](06-engineering.md) — Bazel、测试、CI、风格
8. [07-decisions.md](07-decisions.md) — 决策账本，改动设计前先看这里

## 8. 术语表

| 术语 | 含义 |
|------|------|
| Reactor | 单线程事件循环，持有 epoll 与 epoll 上注册的 timerfd/eventfd/inotify |
| 车道（lane） | 一类执行资源的抽象，决定任务在哪个线程池运行 |
| 实例（instance） | 一个插件 `.so` 被 `create()` 出的一份运行对象，有独立配置与状态 |
| series | `(metric, labels)` 的唯一编号，数据点只带 `series_id` |
| batch | 一次 `step()` 内写入宿主 arena 的列式数据块，提交后不可变 |
| band | 调度优先级带：control > realtime > normal > background |
| 预算（budget） | 单次 `step()` 的时间与字节上限，协作式检查 |
| 背压（backpressure） | 通道达到高水位时向插件返回 `IL_ERR_BACKPRESSURE` |
| quarantine | 只销毁实例、不 `dlclose` 的降级策略 |
| RESYNC | 客户端检测到 seq 缺口后重新订阅、丢弃本地已展示数据的协议动作 |
| DICT | WS 增量字典帧，携带 `series_id → (instance_id, metric, labels, type, unit)` |
| feature | 用户可见的功能条目（插件 + 默认配置 + 展示元数据），经 `/api/v1/features` 勾选启停；一期与插件 1:1 |
| strand | Boost.Asio 的执行序列：同一 strand 上的 handler 不并发，WS 用它替代「每连接一线程」 |
| epoch ns | 自 Unix 纪元起的纳秒时间；WS 与 REST 对外统一用它，宿主内部仍用 monotonic |
| conformance | 每个插件必须通过的一致性测试套件（ABI 协商、生命周期、背压、停止后无回调） |

## 9. 全局待验证项

| 编号 | 待验证内容 | 影响 | 验证方式 |
|------|-----------|------|----------|
| V1 | Boost.Beast + asio 1.90.0 在本仓 Bazel 工具链下的编译成本（头文件重量、编译时间、gcc 9.4 兼容性） | 影响 CI 与本地构建时间 | **已落地**：server 已基于 Beast 构建并通过测试；编译耗时/体积未做基线记录 |
| V2 | pnpm 独立构建 + Bazel genrule（`no-sandbox` + 网络）在容器内的可重复性与缓存命中 | 可能阻塞 CI 的 frontend job | `//web:dist` 与 `//src/server:web_assets` 仍非 hermetic；CI 用 `web_assets_stub` 规避网络 |
| V3 | 单 Reactor 吞吐：1000 实例 × 1 Hz 下的 CPU 占用与定时精度 | 决定是否需要 ReactorPool 分片 | 已做短压测（100 实例 × 1 Hz + 50 WS，0.305 核 / 32.5 MiB）；1000 实例与 15 分钟 soak 未测 |
| V4 | 无 root 环境无法真 attach eBPF（`perf_event_paranoid=4`、`unprivileged_bpf_disabled=2`） | 一期不做 `cpu_ebpf`，本条顺延到二期 | fake backend 契约测试 + root-gated job（见 06） |
| V5 | libbpf 对 CO-RE 特性的支持范围 | 一期不做 `cpu_ebpf`，本条顺延到二期 | 二期先用 `bpf_map__*` 稳定 API，必要时升级 libbpf（需裁决） |

> 本套文档覆盖**设计与当前实现**；里程碑排期与人力分配不在本目录范围（见实现仓库的进度记录）。
