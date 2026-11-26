# 01 · 运行时与调度内核

> 读者：实现 `src/core` 的工程师、需要理解插件何时被调用的插件作者。
> 前置：读完 [README](README.md)；Linux epoll/timerfd 基础。
> 本文定义线程模型、事件循环、定时器、调度算法、预算、背压、慢插件隔离、生命周期状态机与启停顺序。

## 1. 设计目标与约束

| 目标 | 量化口径 |
|------|----------|
| 线程数与插件数量解耦 | 默认 6~8 线程；100 个实例与 10 个实例用同一组线程 |
| 每实例严格串行 | 任一实例同时在途 `step()` ≤ 1（硬不变量，靠调度器不靠锁） |
| 公平性可计算上界 | 同 band 内 ready 实例的等待上界 ≈ 活跃实例数 × 单步预算 |
| 慢插件不污染他人 | 长阻塞插件路由到独立 blocking 池；超预算被 watchdog 发现并停用 |
| 控制面不被数据面阻塞 | 生命周期操作在 management 线程，走 generation + in-flight 屏障 |
| 定时不漂移 | 绝对截止时间 + `CLOCK_MONOTONIC`，不用 interval 累加 |

约束：C++17（本机默认 gcc 9.4 不支持 `std::jthread`/`std::span`），不引入第三方调度器；所有跨线程交接使用侵入式节点或 `shared_ptr` 快照，避免热路径分配。

## 2. 线程模型：四类车道

共 4 类车道。`blocking` 是 `compute` 车道的子池（同一抽象、独立线程池），这样既满足「只有 4 类」的分类，又让阻塞插件互不干扰。

| 车道 | 默认线程数 | 运行什么 | 明确禁止 |
|------|-----------|----------|----------|
| **Reactor** | 1 | `epoll_wait`、timerfd 到期、eventfd 投递、inotify（插件目录） | 采集、序列化、阻塞 syscall、堆分配 |
| **compute**（子池 `compute`） | 2（`compute_threads`，1..N） | `step()`（普通插件）、L1 聚合、WS 帧编码 | 阻塞 syscall（read `/proc` 大文件、sleep） |
| **compute**（子池 `blocking`） | 2（`blocking_threads`） | `step()`（声明 `IL_CAP_BLOCKING_STEP` 的插件） | 无限期阻塞（仍受 `step_timeout_ms` 约束） |
| **server** | 2（`server_threads`，1~2）+ 每 WS 连接 1 writer | HTTP 解析与路由、WS 发送 | 触碰 Scheduler/Catalog 内部状态（只经快照与命令队列） |
| **management** | 1 | 生命周期状态机、配置应用、operation 推进、Catalog 重扫 | 执行插件业务逻辑 |

线程总数 = `1 + compute_threads + blocking_threads + server_threads + #WS连接`。默认 = 1+2+2+2 = 7，加 1~N 个 WS writer。**与实例数无关**。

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
for band in [Control, Realtime, Normal, Background]:
    if go == stop: break
    node = band_queues[band].pop_front()
    if node: band_queues[band].push_back(node_marker)  // 取到后放回队尾 = 天然轮转
             run(node)
```

- **取到即放回队尾**：同一 band 内严格轮转（round-robin），不需要额外的时间片计数。
- **公平上界**：设同 band 活跃实例数为 `A`、单步预算 `B`，则任一 ready 实例等待上界 ≈ `A × B`。默认 `B = 300 µs`，`A = 100` 时上界 ≈ 30 ms——对 1 Hz 采集完全够用。
- **band 分类规则**：生命周期操作 → `Control`；`IL_CAP_PULL_STEP` 且周期 < 100 ms → `Realtime`；其余 → `Normal`；可延迟的聚合/维护任务 → `Background`。band 由实例配置的 `priority` 决定，默认 `Normal`。
- **饥饿保护**：`scheduler.band_reserve`（默认 1）表示每个 band 至少保留 1 个 worker 的执行配额；高 band 洪泛时，低 band 仍每轮至少得到 1 次执行机会。
- **优先级反转**：控制面不持数据面锁。控制路径是 `generation++`（拒绝新输入）→ 撤销触发源 → 等 `in_flight==0`（条件变量 + 超时）→ 资源收尾。共享结构（Catalog、Series 字典、配置）全部用 `shared_ptr` 不可变快照，读者无锁，写者构造新版本后原子替换。

### 5.3 预算（协作式）

| 项 | 默认 | 配置键 | 语义 |
|----|------|--------|------|
| 单步时间 | 300 µs | `scheduler.step_budget_us` | 传给 `step(inst, budget_us, out_flags)` |
| 单步字节 | 64 KiB | `scheduler.step_budget_bytes` | 本步可写入 arena 的上限；超出 `batch_*` 返回 `IL_ERR_BACKPRESSURE` |

- 预算是**协作式**的：宿主只能把 `budget_us` 告诉插件，插件在 `step()` 内自查并提前返回；宿主在 `step()` 返回后才会计时。**同步 C 调用无法被抢占**，这是本设计的已知边界（见 §7、ADR-006）。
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
| 全局 | 所有实例未消费批次总字节（按实例份额 + 弹性借用） | RAM 的 5%，下限 64 MiB | `backpressure.max_in_flight_bytes` |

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

### 8.1 状态图

```
                         ┌──────────────┐
                         │  Discovered  │  (目录扫描发现 .so，未 dlopen)
                         └──────┬───────┘
                     load       │         abi_major/struct_size 不符
                                │        ┌───────────────────────┐
                                ▼        ▼                       │
                         ┌──────────────┐                        │
                         │    Loaded    │                        │
                         └──────┬───────┘                        │
                      create()  │                                │
                                ▼                                │
                         ┌──────────────┐                        │
                         │   Created    │                        │
                         └──────┬───────┘                        │
               configure(dry)   │                                │
                                ▼                                │
                         ┌──────────────┐   configure 失败        │
                         │  Configured  │────────────────────────┤
                         └──────┬───────┘                        │
                         start  │                                │
                                ▼                                ▼
                    ┌──────────────────────┐            ┌──────────────┐
                    │       Running        │            │  Incompatible│
                    └───┬──────────────┬───┘            │  (ABI 不符)  │
              pause     │              │  stop          └──────────────┘
                        ▼              ▼
                 ┌────────────┐  ┌────────────┐          ┌──────────────┐
                 │   Paused   │  │  Stopping  │─────────▶│    Failed    │
                 └─────┬──────┘  └─────┬──────┘  超时    │  (任何一步    │
                  resume │             │ destroy         │   失败)      │
                         └─────────────┤                 └──────┬───────┘
                                       ▼                        │
                                ┌────────────┐                  │
                                │   Stopped  │                  │
                                └─────┬──────┘                  │
                            unref=0   │                         │
                                      ▼                         ▼
                                ┌────────────┐          ┌──────────────┐
                                │  Unloaded  │          │ Quarantined  │
                                │ (句柄按策略)│          │ (句柄驻留)   │
                                └────────────┘          └──────────────┘
```

### 8.2 迁移表

| From | 事件 | To | 约束 |
|------|------|----|------|
| Discovered | `load` | Loaded | `dlopen` 成功；校验 `struct_size`、`abi_major`、必需函数非空、三个 JSON schema 可解析 |
| Discovered | `load`（校验失败） | Incompatible | 保留失败原因（`abi_major_mismatch: plugin=2 host=1`），前端展示而非静默消失 |
| Loaded | `create` | Created | `create(host, config_json, &inst)` 返回 `IL_OK` 且 `inst != nullptr` |
| Created | `configure(dry_run=1)` | Configured | 无副作用校验通过；失败不得污染既有配置 |
| Configured | `start` | Running | `start()` 返回后允许被调度 |
| Running | `pause` | Paused | 撤销定时触发；不再 `step()`；`in_flight` 归零 |
| Paused | `resume` | Running | 从当前 deadline 重新起算，不补跑 |
| Running / Paused | `stop` | Stopping | 拒绝新输入 → 撤销触发源 → 等 `in_flight==0`（超时 `step_timeout_ms`）→ 最终 flush |
| Stopping | `destroy` | Stopped | `destroy(inst)` 返回；此后宿主不再持有任何插件指针 |
| Stopped | `unref==0` | Unloaded | 按 `unload_policy` 决定 `dlclose` / quarantine（见 02 §6） |
| Running / Paused | 超时未收敛 | Failed | 上报 `IL_ERR_TIMEOUT`，句柄进 quarantine |
| 任意 | 崩溃 | Quarantined（进程重启后） | 崩溃转储 + supervisor 重启 |

- 所有迁移**只在 management 线程**执行；数据面只读 `std::atomic<AppliedState>`。
- 每次迁移产生一条 Event：`{id, kind, from, to, revision, error, ts}`，推给 WS EVENT 与 operation。
- `Configured` 是可回滚点：`configure(dry_run=1)` 通过但实际 `configure(dry_run=0)` 失败时，回到上一个 `applied_revision` 的配置，不迁移状态。

## 9. 启动与关闭顺序

### 9.1 启动（严格顺序，任何一步失败即整体退出）

```
1. 解析 CLI + illuminator.yaml（host 全局 schema 校验）
2. 初始化日志（spdlog：stderr + 可选文件 sink）
3. 创建 Clock / Reactor / TimerService
4. 创建 compute 池、blocking 池、management 线程
5. 创建 SeriesRegistry、BatchBuilder 池、Aggregator、Retention
6. Catalog 首次扫描 plugin_dirs（同步扫描，异步加载）
7. 启动 server（bind + listen），注册 /api/v1/health 立即可用
8. Reactor.run() 进入事件循环
9. health 报告 ready=true；开始按配置加载 desired_state=Running 的实例
```

要点：
- **health 先于插件可用**：前端可以立刻连上并展示加载进度，不必等所有插件就绪。
- 插件按 `(priority, instance_id)` 排序后依次 `load → create → configure → start`，单实例失败不影响其他实例。
- 启动阶段的失败写 `load_error`，实例进入 `Failed`，可后续手动重试。

### 9.2 关闭（SIGTERM / SIGINT / `POST /api/v1/shutdown`）

```
1. 置 shutting_down=true；health 返回 503，WS 推 EVENT(shutting_down)
2. 停止接受新连接（server 层 close listen fd；已建立连接给 3 s 优雅期）
3. Management：并行对所有实例执行 stop()（每个实例独立超时 step_timeout_ms，总超时 = 最大的那个 + 1 s）
4. 等所有实例 in_flight==0；对未收敛的实例记 timeout 并跳过 destroy（进程即将退出，交给内核回收）
5. flush L1 retention 到 sink（一期无 sink，仅打印统计）
6. Reactor.stop()（写 eventfd，run() 返回）
7. join compute → blocking → management → server 线程（顺序固定，避免析构期竞争）
8. 按 unload_policy 处理句柄：auto/strict 在 in_flight==0 且无残留线程标记时 dlclose；quarantine 直接退出
9. 日志 flush，退出码 0（有超时实例时为 0，但记录 warning）
```

关键约束：
- **先 stop 再 destroy 再 dlclose**，顺序不可颠倒；
- `destroy` 必须在 `in_flight==0` 之后调用；`destroy` 本身不计入 `in_flight`（由 management 独占）；
- 退出路径不调 `std::exit`（会跳过局部对象析构），用 `_exit` 仅在崩溃处理器中。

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

- 单 Reactor 在 1000 实例规模的实际 CPU 占用（V3，M4 压测）。
- 优先级带的具体阈值（100 ms 分界）为初始取值，需按真实插件周期分布调整。
- `band_reserve` 在极端洪泛下的效果未建模，只有定性保证。
- 进程内无法抢占同步调用（已知边界，不在本期解决）。
