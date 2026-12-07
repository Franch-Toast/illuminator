# 01 · 运行时与调度内核

> 读者：实现 `src/core` 的工程师、需要理解插件何时被调用的插件作者。
> 前置：读完 [README](README.md)；Linux epoll/timerfd 基础。
> 本文定义线程模型、事件循环、定时器、调度算法、预算、背压、慢插件隔离、生命周期状态机与启停顺序。实现侧：`src/core` + `src/runtime/runtime.cc` 的接线。

## 1. 设计目标与约束

| 目标 | 量化口径 |
|------|----------|
| 线程数与插件数量解耦 | 默认 9 个线程（compute 2 + blocking 2 + server 2 + management 1 + timing 1 + L1 1）；100 个实例与 10 个实例用同一组线程 |
| 每实例严格串行 | 任一实例同时在途 `step()` ≤ 1（硬不变量，靠调度器不靠锁） |
| 公平性可计算上界 | 同 band 内 ready 实例的等待上界 ≈ 活跃实例数 × 单步预算 |
| 慢插件不污染他人 | 长阻塞插件路由到独立 blocking 池；超预算被 watchdog 发现并停用 |
| 控制面不被数据面阻塞 | 生命周期操作在 management 线程，走 generation + in-flight 屏障 |
| 定时不漂移 | 绝对截止时间 + `CLOCK_MONOTONIC`，不用 interval 累加 |

约束：C++17（本机默认 gcc 9.4 不支持 `std::jthread`/`std::span`），不引入第三方调度器；所有跨线程交接使用侵入式节点或 `shared_ptr` 快照，避免热路径分配。

## 2. 线程模型：四类车道

共 4 类车道。下表有 5 行 = 4 类车道 + `compute` 的 1 个子池：`blocking` 与 `compute` 是同一抽象下的两个独立线程池，既保持「4 类」的分类，又让阻塞插件互不干扰。

| 车道 / 子池 | 默认线程数 | 运行什么 | 明确禁止 |
|------|-----------|----------|----------|
| **Reactor** | 1（设计车道；当前 runtime 未起独立线程，见下方说明） | `epoll_wait`、timerfd 到期、eventfd 投递、inotify（插件目录） | 采集、序列化、阻塞 syscall、堆分配 |
| **compute**（子池 `compute`） | 2（`compute_threads`，1..N） | `step()`（普通插件）、L1 聚合、WS 帧编码 | 阻塞 syscall（read `/proc` 大文件、sleep） |
| **compute**（子池 `blocking`） | 2（`blocking_threads`） | `step()`（声明 `IL_CAP_BLOCKING_STEP` 的插件） | 无限期阻塞（仍受 `step_timeout_ms` 约束） |
| **server** | 2（`server_threads`，1~2） | HTTP 解析与路由、WS 发送；WS 每连接一个 asio strand + 单在途 `async_write`，**不占独立线程** | 触碰 Scheduler/Catalog 内部状态（只经快照与命令队列） |
| **management** | 1 | 生命周期状态机、配置应用、operation 推进、Catalog 重扫 | 执行插件业务逻辑 |
| **timing** | 1 | `TimerService::DispatchDue` + watchdog 巡检（只写原子槽，不执行控制命令、不编码 EVENT） | 执行控制命令、编码数据帧 |
| **L1** | 1 | `Aggregator::consume`（单写者）、字典增量、`Hub::publish` | 阻塞式 IO |

实际线程数 = `compute_threads + blocking_threads + server_threads + 1(management) + 1(timing) + 1(L1)`，默认 **9**。WS 连接数不影响线程数（每连接只有 strand 与有界队列）。**与实例数无关**。

> 实现取舍：当前 `src/runtime/runtime.cc` 没有启动 `core::Reactor`，timerfd 由 timing 车道以 1 ms 周期调用 `DispatchDue` 驱动；`Reactor` 类与 one-shot/rearm 语义仍在 `//src/core/platform/posix` 中可用，留给需要 epoll 事件源（如 inotify）的路径。该差异记在文末状态表。

### 2.1 为什么不是「每插件一线程」

- 200 个实例就是 200 个线程，8 核容器上互相抢占，指标延迟尾部不可预测；
- 线程栈与 TLS 成本随实例数线性增长；
- 公平性交给 OS CFS，无法给出上界，也无法做预算切片。

代价是同进程无故障隔离：卡死的同步 C 调用无法被抢占。这条限制由 watchdog 发现（§7）与二期进程隔离承接，本期内不假装解决。

### 2.2 车道间通信规则

| 方向 | 机制 | 规则 |
|------|------|------|
| 任意 → Reactor | `Reactor::post(Cb*)`（写入 eventfd + 侵入式队列） | 回调必须 O(1)，不得阻塞 |
| Reactor → compute/blocking | `Scheduler::enqueue(instance_id, reason)` | 只入队，不等待 |
| compute/blocking → Reactor | `post()`；数据走 batch 队列 | 不在 worker 上调用 `epoll_ctl` |
| management → 数据面 | `generation` 递增 + `atomic` 状态发布 | 不持数据面锁 |
| server ← 数据面 | `shared_ptr` 不可变快照（Catalog、Series 字典） | 读者无锁 |

## 3. Reactor 与事件源

```cpp
// src/core/reactor.h（示意）
class Reactor {
 public:
  using Cb = void (*)(void* ctx);          // 函数指针 + ctx，避免 std::function 分配
  int  watch(int fd, uint32_t mask, Cb cb, void* ctx);  // 注册；EPOLLET 语义自行 rearm
  void unwatch(int fd);
  void post(Cb cb, void* ctx);             // 线程安全，写 eventfd 唤醒
  uint64_t now_ns() const;                 // CLOCK_MONOTONIC
  void run();                              // 单线程循环，stop() 后返回
  void stop();
};
```

- **回调形态**：`Cb + void*`（或 `FunctionRef`）+ 预分配的侵入式节点，热路径零 `std::function` 分配。旧实现 `event_loop.h` 用 `std::function`，高频下每次投递都分配，本期改掉。
- **fd 语义**：每个 fd 采用 **one-shot + 显式 rearm**。可读事件处理完必须 `rearm`，否则不再触发；这样事件不会被重复塞进队列。
- **批量返回**：一次 `epoll_wait` 返回的多个事件在同一 tick 内处理，到期实例合并为一次 `Scheduler::enqueue` 批次（§4.3）。
- **错误分发**：`EPOLLERR/EPOLLHUP` 统一走 `on_error` 路径：注销 fd、向实例投递 `IL_ERR_IO` 事件，不抛异常。
- **禁止项**：Reactor 上不做 `read()` 大文件、不做 `dlopen`（放到 management 线程）、不做 JSON 解析（放 server 线程或 management）。

## 4. 定时器

### 4.1 结构：timerfd + 用户态最小堆

```
TimerService
  ├─ int timerfd                 // CLOCK_MONOTONIC, TFD_NONBLOCK|TFD_CLOEXEC
  ├─ MinHeap<TimerEntry>         // 按 abs_deadline_ns 排序
  └─ 字段：now_ns, next_deadline_ns
```

- **不做时间轮**：实例数 < 1000，最小堆 `push/pop` 是 O(log n)，代码量约为时间轮的 1/4，边界用例（同 deadline、取消、重入）更少且更易测。时间轮留作后续，`TimerService` 接口与实现解耦。
- **时钟**：一律 `CLOCK_MONOTONIC`。`system_ns()` 仅用于展示与 WS 帧时间戳换算，绝不用于调度。
- **绝对截止时间**：每个定时器保存 `abs_deadline_ns`，触发后按 `period_ns` 推进 `abs_deadline_ns += period_ns`（不是 `now + period`），避免累积漂移。
- **timerfd 设置**：每次都把 timerfd 重设为「堆顶 deadline - now」，用 `TFD_TIMER_ABSTIME`，精度 1 ms（`it_interval=0`，只做一次性到期）。

### 4.2 错过策略（misfire）

| 策略 | 语义 | 用途 |
|------|------|------|
| `fire_once`（默认） | 落后 N 个周期时只补跑 1 次，随后把 deadline 重置到 `now + period` | 采集类指标：宁可少一个点，不要补出虚假历史 |
| `skip` | 落后即跳过本次，不补 | 对齐到固定窗口的批处理 |
| `backfill` | 按 missed 次数补跑，但有 `max_backfill`（默认 8）上限 | 必须补齐的离散事件（一期默认不用） |

配置项：`scheduler.misfire_policy: fire_once|skip|backfill`。

### 4.3 tick 合并

同一 Reactor tick 内到期的多个实例，合并为**一次** `Scheduler::enqueue_batch(ids)`，把 N 次唤醒压成 1 次 `epoll_wait` 返回 + 1 次 eventfd 写入。

- 合并只影响唤醒次数，不改变每实例的截止时间语义；
- 合并后的批次内按 `(band, deadline)` 排序，保证同一 tick 内的处理顺序确定、可测试；
- 每个实例同时最多存在 1 个「待处理 tick」标记，重复到期直接合并（不会排队成两个任务）。

## 5. 调度器

### 5.1 每实例执行上下文

```cpp
// src/core/scheduler.h（示意）
enum class Band : uint8_t { Control = 0, Realtime = 1, Normal = 2, Background = 3 };

struct InstanceExec {
  std::atomic<ExecState> state;   // Idle | Ready | Running | Quiescing | Stopped
  IntrusiveFifo<Task>    inbox;   // 有界；容量按 backpressure.max_records
  Band                   band;
  Budget                 budget;  // {max_step_us, max_bytes}
  std::atomic<uint32_t>  in_flight;      // 仅 0/1
  uint64_t               scheduled_epoch; // 防重复提交
  uint64_t               next_deadline_ns;
  uint32_t               consecutive_overruns;
};
```

### 5.2 优先级带 + 轮转 + 公平上界

调度结构是**每个 band 一个侵入式 FIFO**，worker 从 `Control` 到 `Background` 依次取：

```
TryTake():                                  # worker 调用；从 next_band_ 起按 band 轮转
  for attempt in bands:
    while slot = bands[cur].pop_front():
      if slot 已不可派发（未占用 / 不在队列 / 无任务）: continue
      if !slot.in_flight.CAS(false, true): continue       # 该实例已有在途任务，跳过
      slot.queued = false
      取出 slot.task_head 处的任务；pending_tick = false（若是定时任务）
      return (slot, task)                                  # 出队即执行，不回队
    切换到下一个 band，清零 band_used_

Complete(slot):                             # 任务返回后由 worker 调用
  slot.in_flight = false
  if slot.task_count != 0: bands[slot.band].push_back(slot)  # 唯一重新入队点
```

- **出队不回队**：轮转靠 band 队列自身的 FIFO 顺序，不靠在途实例回队；唯一重新入队点是 `Complete`，因此 `pop_front` 之后同一实例不会在下一轮被再次取出，直接满足 §1 的「同时在途 ≤ 1」（`src/core/scheduler.cc:171-184`）。
- **单在途的第二道闸**：worker 取到 slot 后做 `in_flight` 的 CAS，失败即跳过——即使同一 slot 被重复入队也不会并发执行。
- **band 前进点**：每个 band 连续派发 `band_reserve` 次后切到下一个 band；所有 band 都取不到时才返回 false（`src/core/scheduler.cc:157`）。
- **公平上界**：设同 band 活跃实例数为 `A`、单步预算 `B`，则任一 ready 实例等待上界 ≈ `A × B`。默认 `B = 300 µs`，`A = 100` 时上界 ≈ 30 ms——对 1 Hz 采集完全够用。
- **band 分类规则**：生命周期操作 → `Control`；`IL_CAP_PULL_STEP` 且周期 < 100 ms → `Realtime`；其余 → `Normal`；可延迟的聚合/维护任务 → `Background`。band 由实例配置的 `priority` 决定，默认 `Normal`。
- **饥饿保护**：`scheduler.band_reserve`（默认 1）表示每个 band 至少保留 1 个 worker 的执行配额；高 band 洪泛时，低 band 仍每轮至少得到 1 次执行机会。
- **优先级反转**：控制面不持数据面锁。控制路径是 `generation++`（拒绝新输入）→ 撤销触发源 → 等 `in_flight==0`（条件变量 + 超时）→ 资源收尾。共享结构（Catalog、Series 字典、配置）全部用 `shared_ptr` 不可变快照，读者无锁，写者构造新版本后原子替换。

### 5.3 预算（协作式）

| 项 | 默认 | 配置键 | 语义 |
|----|------|--------|------|
| 单步时间 | 300 µs | `scheduler.step_budget_us` | 传给 `step(inst, budget_us, out_flags)` |
| 单步字节 | 64 KiB | `scheduler.step_budget_bytes` | 本步可写入 arena 的上限；超出 `batch_*` 返回 `IL_ERR_BACKPRESSURE` |

- 预算是**协作式**的：宿主只能把 `budget_us` 告诉插件，插件在 `step()` 内自查并提前返回；宿主在 `step()` 返回后才会计时。**同步 C 调用无法被抢占**，这是本设计的已知边界（见 §7、[ADR-006](../../.agents/notes/implemented/architecture/2026-11-26-adr-006-cooperative-step-budget.md)）。
- 预算耗尽不算错误：未用完的 tick 直接结束，下一周期重新调度。
- `IL_STEP_MORE` 位在 ABI 中保留（`il_step_flag`），但**一期调度器不实现多 turn 续跑**：插件返回该位置位时，调度器记录一次 `step_more_ignored` 计数、按「本步已完成」处理、重新入队到 band 尾。二期若要支持续跑，只需改调度器而不用改 ABI。
- 每实例记录 `step_us_ewma`、`step_overruns`、`budget_exhausted`，经 REST 快照暴露。

### 5.4 队头阻塞（HOL）的三类来源与对策

| 来源 | 对策 |
|------|------|
| 全局单 FIFO 被慢实例占住 | 不存在：每实例独立 inbox + 每 band 独立队列 |
| 共享 worker 被长任务占住 | 预算切片（time-boxed）+ `IL_CAP_BLOCKING_STEP` 路由到 blocking 子池；两个子池线程数独立 |
| 单实例内部长调用（不可切片） | 契约要求：单次 `step()` 应能在 ~1 ms 内返回；做不到的插件声明 blocking，放宽 `step_timeout_ms` 但仍受其上界约束 |

## 6. 背压：三级限额 + 滞回

每个实例的 inbox 与批次通道同时受三层限额约束：

| 层 | 限额 | 默认 | 配置键 |
|----|------|------|--------|
| 记录数 | 待处理任务/批次的记录条数 | 20 000 | `backpressure.max_records` |
| 字节数 | 单实例未消费批次总字节 | 4 MiB | `backpressure.max_bytes` |
| 全局 | 所有实例未消费批次总字节（按实例份额 + 弹性借用） | RAM 的 5%，下限 64 MiB | `backpressure.max_global_bytes` |

状态机：`Normal → (≥ high_watermark 0.8) → Pressured → (≤ low_watermark 0.5) → Normal`。

- 进入 `Pressured` 时，向插件返回 `IL_ERR_BACKPRESSURE`；插件**必须**降频或丢最旧，并在 `event` 中上报丢弃计数。
- 背压不阻塞 Reactor，也不阻塞别的实例；只对当前实例施加「减速权重」：在 band 内顺延一位，等价于降低其有效采样率。
- 出背压后不清零计数器，`dropped_*` 与 `backpressure_events` 单调递增，便于前端诊断。
- 全局限额被击穿时，按「低优先级 band → 高字节占用实例」顺序丢最旧批次，并置该实例 `RESYNC` 标记。

## 7. 慢插件隔离与 watchdog

### 7.1 三道防线

1. **静态路由**：声明 `IL_CAP_BLOCKING_STEP` 的插件只进 blocking 子池，不占 compute 线程。
2. **协作预算**：`step_budget_us` 让「可切片」的插件主动让出。
3. **watchdog 巡检**（发现，不抢占）：Reactor 上挂 1 s 周期定时器，扫描 `Running` 实例的 `running_since_ns`：
   - 超过 `scheduler.step_timeout_ms`（默认 3000 ms）→ 发 `Stalled` 事件、`stalled_count++`、写警告日志；
   - 连续 `scheduler.stall_limit`（默认 3）次 → 自动 `stop()`；`scheduler.on_stall: stop|quarantine`（默认 `stop`）决定是否进入 `Quarantined`；
   - 进程内无法中断同步调用，watchdog 只能发现。硬隔离留给二期进程模式。

### 7.2 崩溃处理

- `SIGSEGV`/`SIGABRT` 处理器只做异步安全动作：写 `crash-<pid>-<ts>.txt`（实例 id、插件 id、当前 state、最近 32 条事件）、`backtrace_symbols_fd` 到 stderr、然后 `_exit(70)`。
- 不做进程内恢复（同进程恢复不可靠）。重启由外部 supervisor（systemd `Restart=on-failure`）负责，配置项 `restart_on_crash` 只影响生成的 unit 文件模板。

## 8. 生命周期状态机

状态分两层，**不要把两层混成一张图**：

- **实例态**（`InstanceState`，9 种）：一个 `.so` 被 `create()` 出的一份运行对象所处的阶段，由 management 线程推进，数据面只读 `std::atomic`。
- **库态**（`CatalogState`，4 种）：一个 `(plugin_id, abi_major, version)` 的库文件在 Catalog 中的状态，由加载期校验决定，与实例数量无关。

`Unloaded` 与 `Quarantined` **不是实例态**：它们是卸载流程的**结果**，记在库侧（`quarantine_reason` 位掩码与 Loader 的 quarantine 计数），见 [02 §6](02-plugin-abi.md)。

| 层 | 枚举 | 取值 | 代码位置 |
|----|------|------|----------|
| 实例 | `InstanceState` | `Discovered`、`Loaded`、`Created`、`Configured`、`Running`、`Paused`、`Stopping`、`Stopped`、`Failed` | `src/plugin/lifecycle_iface.h:12-22` |
| 库 | `CatalogState` | `available`、`loaded`、`incompatible`、`failed` | `src/plugin/catalog_iface.h:26` |

### 8.1 状态图

```
实例级（9 态）
  Discovered ─load─▶ Loaded ─create─▶ Created ─configure(dry=0)─▶ Configured
                                                                      │
                                          ┌──────── start ───────────┘
                                          ▼
                                       Running ──pause──▶ Paused ──resume──▶ Running
                                          │                  │
                                          └───── stop ───────┴──▶ Stopping ──destroy──▶ Stopped
                                          │
                                          └─ start/stop 失败、超时、权限不足 ──▶ Failed

库级（4 态，与实例态正交）
  Available ─dlopen + 校验通过─▶ Loaded
  Available ─校验失败（abi_major / struct_size / schema / 必需函数）─▶ Incompatible
  Loaded    ─create/configure/start 失败─▶ Failed

注：configure 失败不迁移实例态，也不改变库态（保持原 applied_revision）。
```

关键点：

- `Incompatible` 只由**加载期校验**产生，不由运行期 `configure` 产生；
- 一个库可同时有多个实例，因此库态 `Loaded` 与实例态 `Running` 是两条独立推进的轴；
- `Failed` 是实例态的终点也是可重试点：管理操作可以在清洗资源后重新 `start`。

### 8.2 迁移表

实例态迁移（全部在 management 线程执行）：

| From | 事件 | To | 约束 |
|------|------|----|------|
| Discovered | `load` | Loaded | `dlopen` 成功、校验通过，随后 `create` 才建立实例对象 |
| Loaded | `create` | Created | `create(host, config_json, &inst)` 返回 `IL_OK` 且 `inst != nullptr` |
| Created | `configure(dry_run=1)` | Configured | 无副作用校验通过；失败不得污染既有配置 |
| Created / Configured / Paused | `configure(dry_run=0)` | 不变；`Created` 首次成功时 → Configured | 成功才把 `applied_revision` 推进到新版本；失败保持原 revision 与原状态 |
| Running | `configure(dry_run=0)` | 不变 | 仅当插件置位 `IL_CAP_HOT_RECONFIGURE` 且 `dry_run=0`：撤销触发源 → 等 `in_flight==0` → 调用 → 恢复 |
| Configured | `start` | Running | `start()` 返回后允许被调度 |
| Paused | `start`（resume） | Running | 从当前 deadline 重新起算，不补跑 |
| Running | `pause` | Paused | 撤销定时触发；不再 `step()`；`in_flight` 归零 |
| Running / Paused | `stop` | Stopping | 拒绝新输入 → 撤销触发源 → 等 `in_flight==0`（超时 `step_timeout_ms`）→ 最终 flush |
| Stopping | `destroy` | Stopped | `destroy(inst)` 返回；此后宿主不再持有任何插件指针 |
| Created / Configured / Running / Paused / Stopping | `start`/`stop` 失败、超时、权限不足 | Failed | 上报错误码；资源由宿主回收 |

库态迁移（由 `src/plugin/loader` 在加载事务中推进，见 02 §7）：

| From | 事件 | To | 约束 |
|------|------|----|------|
| Available | `dlopen` + 校验通过 | Loaded | 校验 `struct_size`、`abi_major`、必需函数非空、三个 JSON schema 可解析 |
| Available / Loaded | 校验失败 | Incompatible | 保留失败原因（`abi_major_mismatch: plugin=2 host=1`），前端展示而非静默消失 |
| Loaded | `create`/`configure`/`start` 失败 | Failed | 句柄按 `unload_policy` 处理，可在宽限期后重试 |

- **`configure(dry_run=0)` 失败不迁移实例态**：保持原 `applied_revision` 与当前状态，向调用方返回 `IL_ERR_CONFIG` 与消息；回滚点是上一个 `applied_revision`（`src/plugin/lifecycle.cc:98-129`）。
- **库级 `Incompatible` 只由加载期校验产生**：运行期配置错误一律表达为实例 `Failed` 或 operation `failed{config}`，不会把库标成不兼容。
- 每次迁移产生一条 Event：`{id, kind, from, to, revision, error, ts}`，推给 WS EVENT 与 operation。
- 卸载（`unref==0` 后的 `dlclose` / quarantine）不是状态迁移：按 `unload_policy` 执行后只更新库侧记录（见 02 §6.3）。

## 9. 启动与关闭顺序

### 9.1 启动（严格顺序，任何一步失败即整体退出）

```
1. 解析 CLI + illuminator.yaml（host 全局字段校验，错误退出码 2）
2. 初始化日志（stderr + 可选文件 sink）
3. 启动 compute 池、blocking 池、scheduler runner、L1 线程
4. management 线程内：创建 Catalog / Loader / TimerService / Scanner / Watchdog / timing 车道
5. 同步扫描 plugin_dirs，逐个 probe（只取描述符，失败也发布原因）
6. 发布首份快照（health/plugins/features），ready 返回
7. 启动 server（bind + listen），注册 /api/v1/health 立即可用
8. 按配置 features[].enabled 与 instances[] 提交创建命令
```

要点：
- **health 先于插件可用**：前端可以立刻连上并展示加载进度，不必等所有插件就绪。
- 扫描与 `probe` 失败不阻塞启动：插件以 `failed`/`incompatible` 状态出现在 `/plugins` 与 `/features` 中，并带原因。
- 启动期任何致命错误（端口占用、配置不可解析、监听地址非法）返回退出码 `70`，配置字段错误返回 `2`。

### 9.2 关闭（SIGTERM / SIGINT / `POST /api/v1/shutdown`）

```
1. 置 shutting_down=true；health 返回 503，非 health 请求返回 503
2. Runtime::stop()：通知 management 退出 → join management
   （management 内停止 timing 与 watchdog、取消 pending operation）
3. scheduler runner 停止；compute 池、blocking 池 Stop（排空在途任务）
4. 置 L1 停止标志并唤醒，join L1 线程
5. Server::stop()：关闭 acceptor 与已建立连接（WS 关闭码 1001）
6. 退出码 0
```

关键约束：
- **先停管理面再停数据面**：停止期间不再接受新的 create/configure/start 命令；
- `destroy` 必须在实例 `in_flight==0` 之后调用；`destroy` 本身不计入 `in_flight`；
- 退出路径不调 `std::exit`（会跳过局部对象析构）；崩溃处理器是唯一使用 `_exit` 的地方。

## 10. 不变量与验收

| 不变量 | 验证方式 |
|--------|----------|
| 每实例同时在途 `step()` ≤ 1 | `scheduler_serial_test`：注入断言钩子，在 `step` 内检测重入 |
| 同 band 轮转公平 | `scheduler_fairness_test`：10 实例 × 预算 300 µs，测量每实例两轮之间的间隔上界 |
| 缩略 tick 合并生效 | `timer_merge_test`：100 实例同一 deadline，断言 `epoll_wait` 返回次数为 1 |
| `misfire=fire_once` 不补跑 | `timer_misfire_test`：ManualClock 跳过 5 个周期，断言只执行 1 次 |
| 背压滞回不抖动 | `backpressure_hysteresis_test`：在 0.8/0.5 边界反复穿越，断言状态切换次数有界 |
| 关闭顺序正确 | `shutdown_order_test`：用 MockPlugin 记录调用序列，断言 `stop → destroy → dlclose` |
| watchdog 只发现不抢占 | `watchdog_test`：注入 4 s 的假 `step`，断言产生 `Stalled` 且实例被 stop，无进程崩溃 |

## 11. 未覆盖与待验证

- 1000 实例规模的实际 CPU 占用（V3）：只做过 100 实例 × 1 Hz + 50 WS 的短压测，更大规模未测。
- 优先级带的具体阈值（100 ms 分界）为初始取值，需按真实插件周期分布调整。
- `band_reserve` 在极端洪泛下的效果未建模，只有定性保证。
- 进程内无法抢占同步调用（已知边界，不在本期解决）。

## 实现状态（2026-11-28）

> 口径：`//src/core` 与 `//src/runtime/runtime.cc` 的生产接线均已实现，本文以 runtime 的实际行为为准；`src/server`、`src/cli` 已存在，不再有「未接线」条目。测试目标名以仓库实际结果为准。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §2 线程模型 | compute / blocking 两个 `ThreadPool`；management、timing、L1 各 1 线程；server 线程数来自 `server_threads` | `src/runtime/runtime.cc`、`src/server/server.h:10-14` |
| §2 server 车道 | `io_context` 由 `server_threads`（默认 2）个线程 run；WS 每连接一个 asio strand + 单在途 `async_write`，**无每连接线程** | `src/server/server.cc:17`、`src/server/ws/session.cc:399-420` |
| §2 timing / L1 车道 | timing 线程 1 ms 周期调用 `TimerService::DispatchDue`；L1 线程消费批次、增量字典并 `Hub::publish` | `src/runtime/runtime.cc` |
| §3 Reactor | `Reactor` 类与 POSIX 实现（one-shot + 显式 rearm）可用；**runtime 未启动独立 Reactor 线程**（见下表取舍） | `src/core/reactor.h:45-58`、`src/core/platform/posix/posix_reactor.cc:127` |
| §3 非 Linux 桩 | 接口先行，返回未实现 | `src/core/platform/null/null_platform.cc`；`//src/core/platform/null:null` |
| §4.1 定时器 | timerfd + 最小堆，绝对 deadline + period 推进 | `src/core/timer_service.h:22-52`、`src/core/platform/posix/posix_timer_fd.cc` |
| §4.2 misfire | `fire_once` / `skip` / `backfill` 三策略，`kMaxBackfill = 8` | `src/core/timer_service.h:20`、`:52`；`src/core/timer_service.cc:108-110` |
| §4.3 tick 合并 | 一次 `DispatchDue` 只发一次 `EnqueueBatch`；单实例同 tick 去重 | `src/core/timer_service.cc:132-136`、`src/core/scheduler.cc:123-129` |
| §5.1 执行上下文 | `Band` 枚举、per-slot 任务 FIFO（`kTasksPerInstance = 64`）、`in_flight` 原子闸 | `src/core/scheduler.h:73-91` |
| §5.2 轮转与公平 | 出队在 `Complete` 后重新入队；`band_reserve` 生效；`priority`（字符串或 0..3）映射到 `Band` | `src/core/scheduler.cc:139-170`、`src/runtime/runtime.cc` |
| §5.3 预算 | `Budget{max_step_us=300, max_bytes=64 KiB}`；超预算与预算耗尽分别计数 | `src/core/budget.h:11-14`、`src/core/scheduler.cc:179-180` |
| §5.3 `IL_STEP_MORE` | 置位时计 `step_more_ignored` 并按「本步已完成」处理 | `src/plugin/lifecycle.h:38-40`、`src/plugin/lifecycle.cc:264` |
| §5.4 HOL 对策 | blocking 子池按 `IL_CAP_BLOCKING_STEP` 路由（`scheduler_runner` 执行 step） | `src/runtime/scheduler_runner.cc`、`src/core/thread_pool.h:55-56` |
| §6 背压 | 记录数 / 字节 / 全局三级限额 + 0.8↑ 0.5↓ 滞回；全局量为进程级原子量 | `src/core/backpressure.h:12-19`、`src/core/backpressure.cc:10-19`、`:36-77` |
| §7.1 watchdog | timing 车道启动 `Watchdog`；hooks 只写 per-slot 原子槽，management 循环消费后执行 stop/quarantine 并产生 `watchdog_stall` 事件 | `src/runtime/runtime.cc`、`src/core/watchdog.h:29-60` |
| §7.2 崩溃处理 | `SIGSEGV/SIGABRT/SIGBUS/SIGILL/SIGFPE` → `backtrace_symbols_fd` + `_exit(70)`；`SIGINT/SIGTERM` 置位优雅退出；`SIGPIPE` 忽略 | `src/cli/supervisor.cc:9-31` |
| §8 状态分层 | 实例 9 态 + 库 4 态（见 §8.1） | `src/plugin/lifecycle_iface.h:12-22`、`src/plugin/catalog_iface.h:26` |
| §9 启停顺序 | `Runtime::start/stop` 与 `main` 的实际顺序；配置错误退出码 2、启动失败 70 | `src/runtime/runtime.cc`、`src/cli/main.cc:100-119` |
| §10 验收 | 实际目标：`scheduler_test`（单在途/轮转/band_reserve/tick 去重）、`timer_service_test`、`backpressure_test`、`watchdog_test`、`runtime_test` | `//src/core:*_test`、`//src/runtime:runtime_test` |

### 未实现 / 未验证

| 条目 | 归属 | 说明 |
|------|------|------|
| 独立 Reactor 线程（§2/§3） | 待定 | `core::Reactor` 未在 runtime 中启动；timerfd 由 timing 车道 1 ms 轮询驱动。语义未变（绝对 deadline + 合并投递），但 epoll 事件源（如 inotify）目前不走 Reactor |
| inotify 事件源形态（§3、§4.3） | 已实现但非 Reactor 形态 | `Scanner` 用 `inotify_init1` + 500 ms 去抖，由 management 循环 `poll()`；容器不支持时告警并保留启动扫描（`src/runtime/scanner.cc`） |
| 单 Reactor 1000 实例压测（V3） | 未验证 | 仅做 100 实例 × 1 Hz + 50 WS 短压测（0.305 核 / 32.5 MiB / 丢弃 0）；15 分钟 soak 未做 |
| §10 中 `scheduler_serial_test`、`scheduler_fairness_test`、`timer_merge_test`、`shutdown_order_test` 等**目标名** | — | 语义已被实际目标覆盖，不为对齐文档另建空目标 |
| `band_reserve` 极端洪泛建模 | 未验证 | 只有定性保证 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| Reactor 车道 | §2/§3 为 1 个独立线程，epoll 驱动 timerfd | runtime 未启动 Reactor；timing 车道每 1 ms 调 `DispatchDue` 读取 timerfd | 文档已按实现标注；是否恢复 epoll 事件循环待裁决 |
| 实例状态数量 | §8 画 12 个状态（含 Incompatible / Unloaded / Quarantined） | 实例态 9 种；`incompatible` 属库态，`unloaded`/`quarantined` 记为卸载结果而非状态 | 文档已按实现改写（§8） |
| 背压限额的落地范围 | §6 描述为「每实例 inbox + 批次通道」 | 实现只有批次通道（`BatchPool::Account`），任务队列容量是编译期常量 `kTasksPerInstance` | 当前行为可接受；如需可配置随调度器调整 |
| `Discovered` 态 | §8.1 作为独立「目录扫描发现」阶段 | `Lifecycle` 构造时即置 `kDiscovered`，`Load` 成功立刻迁到 `kLoaded`，该态只是短暂中间态 | plugin 层；当前行为可接受 |
| watchdog 的动作语义 | §7.1 `on_stall: stop\|quarantine` 单一开关 | 两个独立钩子 + 两个阈值（`stall_limit` 触发 stop，`quarantine_after` 触发 quarantine） | 已收敛：§7.1 与 04 §5.1 为 `stall_limit` + `quarantine_after` 两个键 |
