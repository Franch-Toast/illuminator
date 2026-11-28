# 07 · 决策记录（ADR）

> 读者：所有改动架构的人。改设计前先看这里；新增决策用同一模板追加，不删旧条目（被推翻的标记 `Superseded by ADR-XXX`）。
> 模板：决策 / 背景 / 备选 / 理由 / 影响 / 状态。
> 状态取值：`已冻结`（用户或主 Agent 拍板，改动需重新裁决）、`已接受`（本轮设计采纳）、`待验证`（采纳但有 spike 未完成）。

| 编号 | 标题 | 状态 |
|------|------|------|
| ADR-001 | 卸载策略默认 `auto` | 已冻结 |
| ADR-002 | HTTP/WS 用 Boost.Beast + Asio | 已冻结 |
| ADR-003 | 前端 pnpm 独立构建 + genrule 打包 | 已冻结（集成方式待验证） |
| ADR-004 | 一期范围收窄 | 已冻结 |
| ADR-005 | 四类线程车道 | 已冻结 |
| ADR-006 | 预算保留 `IL_STEP_MORE`，不实现多 turn 续跑 | 已冻结 |
| ADR-007 | 定时器用 timerfd + 最小堆，不做时间轮 | 已冻结 |
| ADR-008 | 单 Reactor + 固定有界池（非每插件线程/进程） | 已接受（吞吐待验证） |
| ADR-009 | 插件走纯 C99 ABI | 已接受 |
| ADR-010 | 宿主 slab batch 交接，不用插件 owned batch / SPSC ring | 已接受 |
| ADR-011 | series 字典 + 列式类型化 payload | 已接受 |
| ADR-012 | REST 控制面 + WS 二进制数据面（202/operation/revision） | 已接受 |
| ADR-013 | 插件同进程 `.so`（进程隔离留二期） | 已接受 |
| ADR-014 | L1 聚合放 core，插件只做 L0 采样 | 已接受 |
| ADR-015 | 前端 schema 驱动面板 + 注册表回落 | 已接受 |
| ADR-016 | WS 每连接 strand + 单 `async_write`；对外统一 epoch ns；`series_id` 不复用 | 已接受 |

---

## ADR-001 卸载策略默认 `auto`

**决策**：`unload_policy` 默认 `auto` —— 实例引用计数归零、经过宽限期（`unload_grace_ms`，默认 5000 ms）、且 `in_flight == 0` 时才真正 `dlclose`；任一安全判据不满足则降级 `quarantine`（只销毁实例、句柄驻留到进程退出）。另提供 `quarantine`（永不 dlclose）与 `strict`（无条件 dlclose，供 CI/开发）。CI 用 ASAN 跑 10 000 次卸载回归。

**背景**：同进程 `dlclose` 是实践中最难复现的崩溃源——库内残留线程、TLS 析构、`__cxa_atexit` 在映射解除后触发 use-after-unmap。旧实现只有 `shared_ptr` token 延迟 `dlclose`，没有 in-flight 计数与策略开关。直接选 `quarantine` 安全但拿不到热更新的收益（反复热更新会累积映射）；直接 `strict` 在生产不可接受。

**备选**：
1. 永远 `quarantine`（库常驻）——安全，但映射只增不减、无法在运行时替换实现；
2. 永远 `strict`（立即 dlclose）——热更新体验最好，但生产崩溃风险不可控；
3. `auto`：满足判据才卸载，失败自动降级。

**理由**：方案 3 把「收益」与「风险」解耦——正常路径拿到真卸载，异常路径自动退回安全侧，且降级是**可观测**的（`quarantine_reason` 位掩码对应 C1–C7）。代价是需要一套判据与回归测试，但这是可控的一次性成本。

**影响**：
- 需要在 `src/plugin/loader` 实现引用计数、宽限定时器、`cancel_all` 屏障、quarantine 列表与上限（`max_quarantined`，默认 32）；
- CI 必须包含 ASAN 下的 10 000 次 `load→unload`（06 §6 job 1）；
- **V6 待验证**：glibc 2.31 上 `dlclose` 的真实失败率尚未实测；若回归失败率高，默认值可能需要退回 `quarantine`，届时需重新裁决。

**状态**：已冻结（2026-11-26 用户拍板）。

---

## ADR-002 HTTP/WS 用 Boost.Beast + Asio

**决策**：服务端使用 Boost.Beast（HTTP + WebSocket）+ Boost.Asio，BCR `boost.beast` 1.90.0；单 `io_context`，HTTP 与 WS 同栈；每连接自管有界写队列（不复用库内部缓冲）。

**背景**：候选库在 BCR 的可用性与能力差异很大。`cpp-httplib` 在 BCR 可直接取，但它的 WS 是「每连接一个线程」且没有可查询的内部发送队列，慢客户端会导致内存不可控；`uWebSockets` 性能最好但不在 BCR、需要 C++20（本机 gcc 9.4 编译不了）。

**备选**：
1. `cpp-httplib`（BCR 直取、简单）——需要自己重写 WS 层才能拿到背压；
2. `uWebSockets`（性能最好）——不在 BCR、C++20 门槛、需维护 BUILD 补丁；
3. Boost.Beast + Asio（BCR、C++14 起可用、HTTP/WS 同栈）。

**理由**：一期是**控制面**（低频 REST + 中频 WS），性能瓶颈不在 HTTP 解析；真正需要控制的是**每连接背压**，而 Beast 允许我们完全掌控读写缓冲与队列，天然适配 [03 §7.2](03-data-model.md) 的丢弃策略。Asio 的 `io_context` 模型也让 server 线程数与车道模型一致。`uWebSockets` 的性能优势在 1 kHz × 少量连接下体现不出来，却要付出跨工具链维护成本。

**影响**：
- **V1 待验证**：Beast 头文件重量与 gcc 9.4 下的编译成本、二进制体积；
- 需要自行实现：HTTP 路由、`problem+json` 错误、WS 每连接队列与心跳、优雅关闭；
- 后续若要换库，[04](04-control-plane.md) 的 REST/WS 契约不变，只替换传输实现。

**状态**：已冻结（2026-11-26 用户拍板）。

---

## ADR-003 前端 pnpm 独立构建 + genrule 打包

**决策**：`web/` 用 pnpm 独立构建（`pnpm build` → `dist/`），Bazel 通过 `genrule`（`tags = ["no-sandbox", "requires-network"]`）调用 `scripts/build_web.sh` 产出 `web_dist.tar`，再由 genrule 生成 `web_assets.cc` 编译进二进制。**不引入 aspect_rules_js**。

**背景**：前端进 Bazel 依赖图有两条路：`aspect_rules_js`（一致性好，但与 pnpm workspace、BCR 版本、hoisting 有已知兼容坑）与旁路构建（简单，但 CI 需要两步）。本机 node 20 已 EOL，CI 用 node 22。

**备选**：
1. `aspect_rules_js` + `js_binary` 跑 vite build——统一缓存，但集成风险高；
2. `genrule` + `pnpm`——简单直接，前端团队用标准工具链；
3. 完全不入 Bazel，二进制运行时读 `--web_root` 目录——部署需要额外分发资产。

**理由**：一期前端只有一个应用、没有多个 JS 包共享编译产物，`aspect_rules_js` 的收益（细粒度缓存、跨包依赖）用不上；而它的失败模式（lockfile 解析、node_modules 布局）会阻塞整条 CI。方案 2 把风险限制在单个 genrule 内，失败时可以独立降级为方案 3。

**影响**：
- CI 的 `frontend` job 与 `build-test` 里的 `//web:dist` 分别验证「前端自身可构建」与「Bazel 链路可构建」；
- **V2 待验证**：容器内网络、pnpm store 缓存、`no-sandbox` 下的可重复性；
- 前端依赖升级不触发 Bazel 分析缓存失效以外的额外成本。

**状态**：已冻结（2026-11-26 用户拍板）；集成细节待验证。

---

## ADR-004 一期范围收窄

**决策**：一期只做：核心运行时 + 插件 ABI/热插拔 + 数据模型/聚合 + REST/WS + React 前端 + `cpu_proc` 与 `cpu_ebpf` 两个插件 + 四层测试 + CI。**不做**持久化、前端 ESM 视图插件热挂载、火焰图/栈采样。

**背景**：需求本身列了 9 条，若全部进一期，项目会变成「监控平台 + 前端框架 + 追踪系统」，与「先建立可扩展核心」的目标冲突。

**备选**：全量交付；或按「核心优先、可视化次之、高级分析最后」分层交付。

**理由**：一期的验证目标只有一句话——**新插件能否以最小代价接入并跑通端到端**。任何不服务于这个验证的功能都应推迟。持久化与栈采样都有独立的格式/符号化复杂度，放进一期会稀释核心质量。

**影响**：
- ABI 与数据模型仍为被推迟的能力**预留**（`IL_KIND_SINK`、`IL_CAP_PROFILE`、`IL_TYPE_PROFILE`、L3 层位置），避免二期返工；
- 前端不做 ESM 加载器，但 `panelRegistry` + 未知类型回落保证「旧前端 + 新插件」不会白屏；
- 二期入口：sink 插件、profile 写入 API、ESM 视图包、进程隔离。

**状态**：已冻结（2026-11-26 用户拍板）。

---

## ADR-005 四类线程车道

**决策**：线程模型固定为四类车道：①**Reactor**（1 线程）②**compute**（N 线程，内含 blocking 子池 M 线程，按 `IL_CAP_BLOCKING_STEP` 路由）③**server**（1~2 线程；WS 每连接一个 asio strand + 单在途 `async_write`，不占独立线程）④**management**（1 线程）。另设 timing（1）与 L1（1）两个专用线程。实际线程数与插件数量无关。

**背景**：两位架构师给出不同方案：arch-r1 主张四类车道（Reactor/compute/IO/server/management 五类），archx-r1 主张「单池轮转」。分歧点在「阻塞型插件是否值得独立资源」与「车道数是否过多」。

**备选**：
1. 每插件一个线程——线程数 = 实例数，公平性交给 OS，不可控；
2. 单池轮转（所有任务一个池）——简单，但阻塞插件会占满 worker；
3. 四类车道（blocking 作为 compute 的子池）。

**理由**：`/proc` 读取与 eBPF ring drain 是真实的阻塞来源，单池下 2 个慢插件就能饿死整个 compute 池。把 blocking 作为 compute 车道的**子池**（而非独立第五类）保持了「四类」的分类简洁性，同时拿到隔离收益。管理面单线程则保证生命周期迁移串行、无需锁。

**影响**：
- 配置项 `compute_threads`、`blocking_threads`、`server_threads`；
- 插件必须正确声明 `IL_CAP_BLOCKING_STEP`，否则会被误路由到 compute 池并触发 watchdog；
- 线程数固定带来「同进程无故障隔离」的已知限制（见 ADR-013）。

**状态**：已冻结（2026-11-26 主 Agent 裁决）。

---

## ADR-006 预算保留 `IL_STEP_MORE`，不实现多 turn 续跑

**决策**：ABI 定义 `IL_STEP_MORE` 标志位，但一期调度器**不实现**多 turn 续跑状态机：插件返回该位时，调度器记 `step_more_ignored` 计数并按「本步已完成」处理。

**背景**：arch-r1 设计了 8 turns 的续跑状态机（预算耗尽后保留实例上下文继续执行），archx-r1 只做协作式预算。续跑能提升单实例吞吐，但引入「实例长时间占用 worker」「续跑中被打断」「配置变更与续跑交错」等一批状态。

**备选**：
1. 完整续跑状态机（8 turns 上限）；
2. 纯协作式预算（插件自己切片，一次 `step` 一次返回）；
3. 保留 ABI 位但调度器不实现（折中）。

**理由**：一期两个 CPU 插件的单次采集都在微秒级，续跑没有收益；而状态机是典型的「过度设计」入口。保留 ABI 位使得二期实现时**不需要改插件 ABI**，只是调度器多一条路径——这是成本最低的前向兼容。

**影响**：
- 插件作者文档必须写清：「返回 `IL_STEP_MORE` 在一期无效，请自行保证单次 `step` 可完成」；
- 监控指标里保留 `step_more_ignored`，用于判断二期是否需要真的实现；
- 二期若实现，需要新增 `Budget::max_turns` 与实例上下文快照，不影响 ABI。

**状态**：已冻结（2026-11-26 主 Agent 裁决）。

---

## ADR-007 定时器用 timerfd + 最小堆，不做时间轮

**决策**：定时器实现为 `timerfd`（`CLOCK_MONOTONIC`、`TFD_TIMER_ABSTIME`）+ 用户态最小堆；错过策略默认 `fire_once`；同一 tick 到期合并为一次投递。不实现分层时间轮。

**背景**：arch-r1 建议 6 级 × 64 槽时间轮（1 ms 粒度、覆盖 4 h），archx-r1 建议最小堆。实例数预期 < 1000。

**备选**：
1. 分层时间轮——`O(1)` 插入/到期，但实现复杂（级联、取消、同槽多定时器）且边界用例多；
2. 最小堆 + timerfd——`O(log n)`，代码量约为时间轮 1/4；
3. 纯轮询（固定 tick 扫全表）——精度差、CPU 浪费。

**理由**：`n < 1000` 时 `log₂(1000) ≈ 10`，每次插入/弹出的比较成本可忽略；而时间轮的实现风险（级联错误导致定时器漂移或丢失）远高于收益。timerfd 已经保证「无定时任务时不唤醒」。

**影响**：
- `TimerService` 接口与实现解耦，未来换时间轮只替换实现；
- 需要处理：同 deadline 的稳定排序、取消（惰性删除）、重入（回调内增删定时器）；
- 精度 1 ms，不承诺更高（采集周期 ≥ 100 ms）。

**状态**：已冻结（2026-11-26 主 Agent 裁决）。

---

## ADR-008 单 Reactor + 固定有界池

**决策**：采用「单 Reactor + 分车道固定池」，而非「每插件一个反应堆」或「每插件一个进程」。

**背景**：三种执行内核形态的代表性权衡（对比表见评审材料）：

| 维度 | 单 Reactor + 池 | 每插件一线程 | 每插件一进程 |
|------|-----------------|--------------|--------------|
| 线程数 | 固定 9（默认） | O(实例数) | O(实例数) 进程 |
| 公平性 | 显式可控（band + 预算） | 依赖 OS CFS | 依赖 OS |
| 数据共享成本 | 零 | 零 | 高（IPC + 序列化） |
| 热插拔 | `dlopen` 简单 | 简单 | 需 fork/exec 协议 |
| 故障隔离 | 无 | 无 | 最强 |

**备选**：见上表。

**理由**：200 个线程在 8 核容器上互相抢占，指标延迟尾部不可预测，且线程栈与 TLS 成本高；进程隔离会把一期复杂度推高一个量级（IPC 协议、生命周期、日志转发、崩溃回收），与「一期只做核心 + 两个插件」的目标不匹配。同进程的隔离靠「独立队列 + 预算 + 车道 + watchdog」拿到「够用」的程度。

**影响**：
- **V3 待验证**：单 Reactor 在 1000 实例 × 1 Hz 下的 CPU 占用（估算 < 5%，未实测）；
- `ReactorPool` 接口预留，需要时可分片，不影响上层；
- 崩溃隔离明确不做，靠 supervisor 重启（ADR-013）。

**状态**：已接受（吞吐待验证）。

---

## ADR-009 插件走纯 C99 ABI

**决策**：插件边界是纯 C99：唯一导出 `il_plugin_entry()`，返回 `const il_plugin_v1*`（函数指针 vtable）；`struct_size` + `abi_major/minor` 协商；能力位；三个 JSON schema（config/metric/ui）；生命周期 `create/configure(dry_run)/start/step/pause/stop/destroy`；边界禁止 C++ 类型、异常、STL。

**背景**：旧 `pipeline_api.h` 虽然 `extern "C"`，但工厂返回 `Pipeline*`（C++ 对象），文档也承认「SDK 需要兼容的编译器、标准库与头文件」；版本号要求完全相等，没有 `struct_size`，没有 schema 与能力位。这使插件无法跨编译器版本存在，也无法演进。

**备选**：
1. 继续用 C++ 接口（`extern "C"` 返回 C++ 对象）——最简单，但绑死编译器/标准库；
2. 纯 C ABI + 函数指针 vtable + `struct_size`；
3. 外部进程协议（gRPC/共享内存）——本期过重。

**理由**：方案 2 是唯一同时满足「跨语言（C/C++/Rust）」「可演进（尾部追加字段）」「可诊断（拒绝有原因）」的形态。代价是插件作者要手写 vtable 与 POD 结构，但可以用 `testkit` 的骨架模板降低门槛。

**影响**：
- `src/abi` 零依赖，CI 检查其不 include STL；
- 插件编译加 `-fno-exceptions -fno-rtti -fvisibility=hidden`；
- 每个插件必须过 conformance 套件（02 §9）；
- JSON schema 成为配置与 UI 的单一真相，前端表单与 REST 校验共用。

**状态**：已接受。

---

## ADR-010 宿主 slab batch 交接

**决策**：插件把数据写进**宿主预分配**的 batch arena（`batch_begin/batch_series/batch_append_*/batch_commit`），提交时只转移所有权指针。插件不向宿主 `malloc`，宿主不向插件 `free`。一期不用共享内存 SPSC ring。

**背景**：四种数据通道形态的对比：

| 形态 | 拷贝 | ABI 演进 | 跨进程复用 | 复杂度 |
|------|------|----------|-----------|--------|
| 回调逐条 emit | 每条一次 | 易 | 否 | 最低 |
| 插件返回 owned batch | 零 | 中（需约定分配器/释放回调） | 可 | 中 |
| 共享内存 SPSC ring | 零 | 难（布局变化即破坏） | 是 | 高（内存序、回绕、双向背压） |
| 宿主 arena + batch builder | 零 | 易（builder 是函数不是布局） | 是（字节流可投递） | 中 |

**理由**：owned batch 把「分配器不匹配」这个 C ABI 最常见的坑留给插件作者；ring 在一期同进程场景下只增加复杂度（拷贝成本 ≈ 12 B/点 × 10 k 点/s ≈ 120 KB/s，可忽略）。arena 同时满足零拷贝、配额可控（背压有明确归属）、跨进程可复用（batch 字节流可直接投递）。

**影响**：
- 所有 batch 内存由宿主配额管理，背压自然落在 `batch_*` 的返回值上；
- 插件在 `step` 内必须成对 `batch_begin/commit|abort`；
- 二期做进程隔离时，同一字节流可通过 ring 或 socket 传递，ABI 不变。

**状态**：已接受。

---

## ADR-011 series 字典 + 列式类型化 payload

**决策**：所有数据统一为「`series_id` + 类型化 payload」；`series_id` 由宿主在 `batch_series` 中分配，字典经 WS DICT 帧下发一次；五种类型（counter/gauge/histogram/event/profile）各自固定编码，列式存储，内存布局与线缆同构。

**背景**：旧 `DataBatch` 每条记录是 `unordered_map<string_view, FieldValue>` + `std::variant`，每点一次哈希 + 一次分配；且 metric 名、标签在每条记录里重复。

**备选**：
1. 行式 + 变体（旧方案）——灵活，热路径不可接受；
2. 列式 + 字典 id（本方案）；
3. 纯 Protobuf——通用但每帧解析成本高，前端需要完整 proto 运行时。

**理由**：监控数据的形状是**规则**的（同一 series 周期采样），列式编码把「重复的标签」压成一次字典传输，把「每点 32+ 字节」压到约 12 字节；同构布局让 WS 编码只是 `memcpy`，前端可用 `TypedArray` 直读。方案 3 的通用性换来的是每帧解析成本与前端依赖。

**影响**：
- 基数保护成为必需（`max_series_per_instance`），否则标签爆炸会打爆内存；
- Sink/持久化（二期）可以直接落 batch 字节流；
- 事件的任意属性表达能力受限（属性值限数值/字符串），复杂结构留给 profile 或自定义 sink（已知取舍）。

**状态**：已接受。

---

## ADR-012 REST 控制面 + WS 二进制数据面

**决策**：控制面走 REST（`/api/v1/...`），变更类请求返回 `202 + Location: /operations/{id}`，支持 `Idempotency-Key` 与 `If-Match` 双版本（`desired_revision` / `applied_revision`），冲突 409/412；数据面走 WebSocket 二进制帧（16 B 头 + DICT/DATA/EVENT/RESYNC），seq 单调，慢订阅者丢最旧 DATA 并置 RESYNC。

**背景**：旧实现完全没有 HTTP/WS 层（文档明确「本期未实现」），配置只能改文件重启。若控制面也走 WS，则需要自己实现请求-响应关联、错误语义、缓存与幂等，成本远高于直接用 HTTP 语义。

**备选**：
1. 全 WS（单连接、自定义 RPC）——连接数少，但错误/幂等/缓存全部自造；
2. 全 REST + SSE ——SSE 是文本协议，二进制数据需要 base64，带宽与解析成本翻倍；
3. REST 控制 + WS 二进制数据（本方案）。

**理由**：REST 天然表达「资源 + 异步操作 + 条件请求」，且前端 `@tanstack/query` 与运维脚本都能直接用；WS 二进制在 1 kHz × 多 series 下比 JSON 文本省一个数量级的带宽与解析时间。分离后两条链路可独立演进与限流。

**影响**：
- operation 状态机与幂等表是新增状态（内存有界：200 条 operation、60 s 幂等窗口）；
- WS 需要自定义帧协议与背压队列（04 §7）；
- 双版本使「提交成功」与「应用成功」可区分，前端可显示 `pending_revision`。

**状态**：已接受。

---

## ADR-013 插件同进程 `.so`，进程隔离留二期

**决策**：一期插件以同进程 `.so` 加载；不提供崩溃隔离、资源限制、沙箱。崩溃由 SIGSEGV 处理器写转储 + supervisor 重启进程承接。

**背景**：进程隔离是「真正解决慢插件与崩溃插件」的唯一手段，但需要 IPC 协议、共享内存 ring、生命周期编排、日志转发，是一期工作量的数倍。

**备选**：同进程 `.so`；子进程 + 共享内存；子进程 + gRPC。

**理由**：一期的核心问题是「插件边界能否演进」，而不是「恶意/崩溃插件的隔离」——后者在本机可信插件的场景下优先级低。ABI 全部 POD + batch 自描述的设计，使得二期换成子进程时插件实现可以原样复用（同一 `il_plugin_v1` 在子进程内实现，宿主通过共享内存 ring + fd 传递）。

**影响**：
- 明确写入文档：watchdog 只能发现、不能抢占；
- `restart_on_crash` 由外部 supervisor 实现（生成 systemd unit 模板）；
- 二期评估点：单插件崩溃导致整机采集中断的实际频率。

**状态**：已接受。

---

## ADR-014 L1 聚合放 core，插件只做 L0 采样

**决策**：插件只负责「取原始值并写入 batch」（L0）；counter→rate、rollup 窗口、min/max/avg、histogram 合并、retention 全部在 core 的 Aggregator（L1）；查询期降采样在 server（L2）；持久化留给 sink（L3，一期空）。

**背景**：如果把 rate 计算放到插件，每个插件都要实现一遍回绕/重置检测，算法会有 N 个版本、N 套单元测试，且前端断线重连时无法统一回补。

**备选**：插件自算 rate；core 统一算。

**理由**：算法只有一份才能被集中测试（尤其是回绕、重置、窗口对齐这些边界）。插件保持「笨」也降低了新插件的门槛——写一个 `/proc` 读取器只需要解析与 `batch_append`。

**影响**：
- 插件输出的 `counter` 必须是**原始累计值**，不能是已差分的值；
- L1 retention 使前端重连能立即拿到基线；
- 聚合任务在 worker 上执行，不在 Reactor（01 §4）。

**状态**：已接受。

---

## ADR-015 前端 schema 驱动面板 + 注册表回落

**决策**：面板由插件的 `ui_schema_json` 声明（`panels[]`：`type/title/span/query/options`），前端用 `panelRegistry` 按 `type` 分发；未知 `type` 回落 `JsonPanel`（只读），不白屏；布局存 localStorage，新面板追加到尾部。

**背景**：需求要求「前端布局需支持插件持续新增」。若每个插件在前端写一个页面，新增插件必须改前端并重新发版；若做任意拖拽拓扑编辑，则超出「监控面板」的合理复杂度。

**备选**：
1. 每插件一个前端页面（硬编码路由）——新增插件必须改前端；
2. schema 驱动 + 有限面板类型注册表（本方案）；
3. 任意布局编辑器 / 可视化 DSL——复杂度高，一期不必要。

**理由**：方案 2 在两类需求间取平衡：**新增监控项**只需写 `ui_schema_json`（零前端改动），**新可视化**才需要注册新组件（一次改动，多插件复用）。回落策略保证版本错配时降级而不是崩溃——这正是旧实现缺失的。

**影响**：
- `ui_schema` 的字段成为插件契约的一部分（需在 02 的 schema 校验中检查 ≤ 64 KiB、panel 数 ≤ 64）；
- 一期不支持 ESM 视图插件（ADR-004），二期再评估；
- 面板类型清单（timeseries/heatmap/stat/table/list/gauge）需要文档化并保持稳定。

**状态**：已接受。

---

## ADR-016 WS 每连接 strand + 单 `async_write`；对外统一 epoch ns；`series_id` 不复用

**决策**：三项实现层决策，服务端与前端均按此实现：

1. **WS 并发模型**：每连接一个 Boost.Asio `strand`，同一时刻只有一个在途 `async_write`；不再为每个连接分配 writer 线程。有界发送队列（`ws_queue_bytes`/`ws_queue_frames`）不变，控制帧队列满时关闭连接（1008）。
2. **时间域**：WS（HELLO/DICT 引用/DATA/EVENT/SUBSCRIBE `since_ns`）与 REST 对外统一使用 **epoch 纳秒**；宿主内部仍用 `CLOCK_MONOTONIC`，由 L1 用**单锚点**（`steady_anchor_ns`/`epoch_anchor_ns`）转换，`delta_u32_us` 只改基准、absolute 重写时间数组。前端用 HELLO 的 `server_time_ns` + `performance` 锚点，不按数值猜 offset。
3. **`series_id` 生命周期**：进程内单调递增、**不复用**。实例销毁后不归还 id，避免旧 DATA 落到新 owner；u32 耗尽按配额错误（`IL_ERR_QUOTA`）处理。

**背景**：早期设计写「每连接一个 writer 线程」「series_id 删除后归还复用」，实现时发现前者把线程数与连接数耦合（50 连接即多 50 线程），后者的复用窗口会让旧批次的 DATA 引用到新 owner 的字典条目，必须额外同步排空逻辑才能安全。

**备选**：
1. 每连接 writer 线程——语义简单，但线程数与连接数耦合；
2. 每连接 strand + 单在途写——单线程即可串行化写，队列语义不变；
3. `series_id` 复用 + 排空/重绑协议——省 id 空间，但引入额外的时序约束。

**理由**：方案 2 把「同时只有一帧在写」的语义交给 asio 执行序列保证，线程数固定、背压逻辑不变；`series_id` 不复用则从根上消除了「旧 DATA 误入新 owner」这一类竞态，u32 空间（约 42 亿）对单进程监控场景足够。epoch ns 统一让前端与 REST/日志对时不需要维护多套时间基准。

**影响**：
- WS 的 `seq` 只在真正写帧时分配，RESYNC 不会插到旧 DATA 之前；
- L1 是唯一的 monotonic→epoch 转换点，其他层不得再做转换；
- 前端按 `(instance_id, series_id)` 绑定 series，不能跨 session 缓存 id；
- 若未来 `series_id` 空间耗尽，需要引入 run_id 或重启进程，而不是回收 id。

**状态**：已接受（2026-11-28，随实现落地）。

---

| 方案 | 结论 | 原因 | 相关 ADR |
|------|------|------|----------|
| 每插件一个线程 | 否决 | 线程数与实例数耦合，公平性不可控 | ADR-008 |
| 每插件一个进程 | 推迟（二期） | 一期复杂度不匹配 | ADR-013 |
| 共享内存 SPSC ring | 推迟（二期） | 同进程收益低、布局即 ABI | ADR-010 |
| 分层时间轮 | 推迟 | 实例数 < 1000，实现风险 > 收益 | ADR-007 |
| `cpp-httplib` | 否决 | WS 每连接一线程、无背压查询 | ADR-002 |
| `uWebSockets` | 否决 | 不在 BCR、需 C++20 | ADR-002 |
| `aspect_rules_js` | 否决（一期） | 集成风险，收益用不上 | ADR-003 |
| 8 turns 预算续跑 | 推迟 | 过度设计，ABI 位已保留 | ADR-006 |
| 前端 ESM 视图插件 | 推迟（二期） | 需要同源版本约束与沙箱 | ADR-004 |
| 通用 DAG / 插件依赖解析 | 否决 | 一期只有 source 插件 | ADR-004 |
