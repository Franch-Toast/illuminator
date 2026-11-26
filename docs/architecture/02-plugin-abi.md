# 02 · 插件 ABI 与热插拔

> 读者：要写新监控插件的工程师、实现 `src/plugin` 的工程师。
> 前置：C 语言结构体布局、`dlopen`/`dlclose` 语义。
> 本文是插件契约的唯一真相。代码与本文不一致时，以本文为准并提 MR 修订。

## 1. 设计目标

| 目标 | 手段 |
|------|------|
| 跨语言可实现 | 纯 C99 头文件，不出现 C++ 类型、异常、STL、虚函数、RTTI；C/C++/Rust 都能实现 |
| 可演进 | `struct_size` + `abi_major/minor` 双向协商；结构体只允许尾部追加 |
| 零拷贝 | 数据写在宿主预分配的 batch arena 中，提交时只转移指针 |
| 无分配器不匹配 | 插件不向宿主 `malloc`，宿主不向插件 `free` |
| 可诊断 | 拒载/失败都有结构化原因，前端展示 `incompatible` / `load_error`，不静默消失 |
| 可卸载 | 每个跨边界调用都有 `in_flight` 记账，配合 `cancel_all` 与句柄驻留策略 |

## 2. 完整头文件（`src/abi/il_plugin.h`）

```c
/* illuminator 插件 ABI v1 — 纯 C99，可被 C / C++ / Rust 实现。
 * 边界规则：不出现 C++ 类型、异常、STL 容器、虚函数、RTTI；
 *           不要求字符串 NUL 结尾；所有权成对（create/destroy、begin/commit|abort）。 */
#ifndef ILLUMINATOR_ABI_IL_PLUGIN_H_
#define ILLUMINATOR_ABI_IL_PLUGIN_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IL_ABI_MAJOR 1u
#define IL_ABI_MINOR 0u

/* ---------- 基础类型 ---------- */

typedef int32_t il_errc;

enum {
  IL_OK                = 0,
  IL_ERR_INVALID_ARG   = 1,
  IL_ERR_UNSUPPORTED   = 2,  /* 平台/内核能力不支持 */
  IL_ERR_CONFIG        = 3,  /* 配置 schema 或语义校验失败 */
  IL_ERR_STATE         = 4,  /* 当前生命周期状态不允许该调用 */
  IL_ERR_IO            = 5,
  IL_ERR_PERMISSION    = 6,  /* 如 eBPF 需要 root 而当前无权限 */
  IL_ERR_BACKPRESSURE  = 7,  /* arena 或通道满，插件应降频/丢最旧 */
  IL_ERR_TIMEOUT       = 8,
  IL_ERR_QUOTA         = 9,  /* 超出 max_series_per_instance 等配额 */
  IL_ERR_INTERNAL      = 10,
  IL_ERR__MAX          = 11
};

typedef struct il_str { const char* data; size_t len; } il_str;

typedef struct il_status {
  il_errc code;      /* IL_OK == 0 表示成功 */
  il_str  message;   /* 失败时的 UTF-8 说明；生命周期：本次调用内有效 */
} il_status;

static inline il_status il_ok(void) {
  il_status s; s.code = IL_OK; s.message.data = 0; s.message.len = 0; return s;
}

/* ---------- 能力位（host 与插件双向声明） ---------- */

enum il_capability {
  IL_CAP_PULL_STEP       = 1u << 0, /* host 通过 step() 驱动采样 */
  IL_CAP_PUSH_EMIT       = 1u << 1, /* 插件在自有线程内 emit，经 host.wakeup 通知（一期不启用） */
  IL_CAP_HISTOGRAM       = 1u << 2, /* 会输出 histogram */
  IL_CAP_EVENT           = 1u << 3, /* 会输出 event */
  IL_CAP_PROFILE         = 1u << 4, /* 会输出栈采样（v1.0 无写入 API，位保留） */
  IL_CAP_NEEDS_ROOT      = 1u << 5, /* 加载/启动时校验权限，前端展示提示 */
  IL_CAP_BLOCKING_STEP   = 1u << 6, /* step() 可能阻塞，路由到 blocking 子池 */
  IL_CAP_HOT_RECONFIGURE = 1u << 7, /* 支持运行中 configure(dry_run=0) */
  IL_CAP__MAX            = 1u << 8
};

/* step() 通过 *out_flags 返回的标志 */
enum il_step_flag {
  IL_STEP_MORE     = 1u << 0, /* 预留：本步未完成，希望续跑。一期调度器忽略此位 */
  IL_STEP__MAX     = 1u << 1
};

enum il_kind {
  IL_KIND_SOURCE    = 1, /* 产出指标：cpu_proc / cpu_ebpf */
  IL_KIND_PROCESSOR = 2, /* 加工已有 series */
  IL_KIND_SINK      = 3, /* 落盘/转发（一期不做） */
  IL_KIND__MAX      = 4
};

enum il_value_type {
  IL_TYPE_COUNTER   = 1, /* u64 单调累计 */
  IL_TYPE_GAUGE     = 2, /* f64 瞬时值 */
  IL_TYPE_HISTOGRAM = 3, /* u64[n] 桶计数 */
  IL_TYPE_EVENT     = 4, /* 离散点 */
  IL_TYPE_PROFILE   = 5, /* 栈采样（v1.0 预留） */
  IL_TYPE__MAX      = 6
};

/* ---------- host 服务表 ---------- */

typedef struct il_host_v1 {
  uint32_t struct_size;  /* = sizeof(il_host_v1) */
  uint32_t abi_minor;    /* host 支持的最高 minor */
  void*    ctx;          /* 宿主上下文，插件不解释 */

  /* 日志：level 见 il_log_level；线程安全；同步写，不得在热路径高频调用 */
  void (*log)(void* ctx, int32_t level, il_str msg);

  /* 批次写入：数据写在宿主 arena，提交后所有权移交宿主。
   * batch_begin(instance, max_bytes, &batch)  —— 取得一个可在本步写入的批次
   * batch_series(...)                        —— 声明/查找 series，返回实例内稳定的 series_id
   * batch_append_counter/…                   —— 追加样本
   * batch_commit(batch)                      —— 提交；此后 batch 指针不可再用
   * batch_abort(batch)                       —— 放弃本批次，宿主回收内存
   * 以上均为实例亲和：只能在该实例的 step() 调用栈内使用。 */
  il_status (*batch_begin)  (void* ctx, void* instance, uint32_t max_bytes, void** out_batch);
  il_status (*batch_series) (void* ctx, void* batch, il_str metric,
                             const il_str* keys, const il_str* vals, uint32_t n_keys,
                             uint8_t value_type, uint32_t* out_series_id);
  il_status (*batch_append_counter)(void* ctx, void* batch, uint32_t series_id,
                                    uint64_t ts_ns, uint64_t value);
  il_status (*batch_append_gauge)  (void* ctx, void* batch, uint32_t series_id,
                                    uint64_t ts_ns, double value);
  il_status (*batch_append_hist)   (void* ctx, void* batch, uint32_t series_id,
                                    uint64_t ts_ns, const uint64_t* counts, uint32_t n_buckets);
  il_status (*batch_append_event)  (void* ctx, void* batch, uint64_t ts_ns,
                                    il_str name, const il_str* keys, const il_str* vals,
                                    uint32_t n_keys, double value, int32_t has_value);
  il_status (*batch_commit)(void* ctx, void* batch);
  void      (*batch_abort) (void* ctx, void* batch);

  /* 单调时钟（ns），等价 CLOCK_MONOTONIC；供插件打时间戳，不要自己调 clock_gettime */
  uint64_t (*now_ns)(void* ctx);

  /* push 模式通知（IL_CAP_PUSH_EMIT）：插件线程调用，宿主把该实例投递到调度器。
   * 一期插件禁止调用；未经声明使用属未定义行为。 */
  void (*wakeup)(void* ctx, void* instance);

  /* 卸载兜底：撤销本实例登记的所有回调（timer/fd/post），返回后保证不再回调。
   * 幂等；可在任意线程调用；卸载路径上由宿主先调用。 */
  void (*cancel_all)(void* ctx, void* instance);

  /* 上报诊断事件（不进数据面）：severity 见 il_severity。
   * 例：eBPF 无权限时 notify(..., IL_SEV_WARN, "permission_denied", "...") */
  void (*notify)(void* ctx, void* instance, int32_t severity, il_str code, il_str message);
} il_host_v1;

enum il_log_level { IL_LOG_TRACE = 0, IL_LOG_DEBUG = 1, IL_LOG_INFO = 2,
                    IL_LOG_WARN = 3, IL_LOG_ERROR = 4, IL_LOG_CRITICAL = 5 };
enum il_severity  { IL_SEV_INFO = 0, IL_SEV_WARN = 1, IL_SEV_ERROR = 2 };

/* ---------- 插件描述符 ---------- */

typedef struct il_plugin_v1 {
  /* --- 描述字段（create 之前由宿主读取） --- */
  uint32_t struct_size;      /* = sizeof(il_plugin_v1) */
  uint32_t abi_major;
  uint32_t abi_minor;
  uint32_t kind;             /* il_kind */
  uint64_t capabilities;     /* il_capability 位或 */
  il_str   id;               /* 稳定标识，例 "cpu_proc"；用于 (id, abi_major, version) 索引 */
  il_str   display_name;     /* 展示名 */
  il_str   version;          /* semver，例 "1.0.0"，与 ABI 版本独立 */
  il_str   config_schema_json;  /* JSON Schema 2020-12，描述实例配置 */
  il_str   metric_schema_json;  /* 输出指标声明：名称/类型/单位/标签名/直方图桶边界 */
  il_str   ui_schema_json;      /* 前端面板描述，见 05-frontend.md */

  /* --- 生命周期函数（全部为必需，不可为空） --- */
  il_status (*create)   (const il_host_v1* host, il_str config_json, void** out_inst);
  il_status (*configure)(void* inst, il_str config_json, int32_t dry_run);
  il_status (*start)    (void* inst);
  il_status (*step)     (void* inst, uint32_t budget_us, uint32_t* out_flags);
  il_status (*pause)    (void* inst);
  il_status (*stop)     (void* inst, uint32_t timeout_ms);
  void      (*destroy)  (void* inst);
} il_plugin_v1;

/* ---------- 唯一导出符号 ---------- */

/* 返回指向库内静态常量的描述符；不得分配、不得抛异常、可被多次调用。
 * 同一 .so 内必须且只能导出这一个 illuminator 相关符号。 */
const il_plugin_v1* il_plugin_entry(void);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* ILLUMINATOR_ABI_IL_PLUGIN_H_ */
```

**一期不包含**：`probe()` 健康检查（用 `step()` + `notify()` 表达）、profile 写入 API、插件间注册表、动态能力协商回调。这些都在 v1.x/v2 的演进路径上，见 §8。

## 3. 版本协商

加载顺序（全部在 management 线程）：

1. `dlopen(path, RTLD_NOW | RTLD_LOCAL)`；失败 → `load_error{dlopen_failed}`。
2. `dlsym("il_plugin_entry")`；失败 → `load_error{symbol_missing}`。
3. 取 `p = il_plugin_entry()`；`p == NULL` → `load_error{entry_null}`。
4. `p->struct_size >= offsetof(il_plugin_v1, create) + sizeof(void*)`，即至少包含全部 7 个函数指针 → 否则 `incompatible{struct_too_small}`。
5. `p->abi_major == IL_ABI_MAJOR`（一期只接受 1）→ 否则 `incompatible{abi_major_mismatch: plugin=2 host=1}`。
6. `p->abi_minor` 任意；宿主按 `min(p->struct_size, sizeof(il_plugin_v1))` 读取字段，插件只会看到自己结构体内的字段。
7. 七个函数指针均非空 → 否则 `incompatible{fn_null: <name>}`。
8. `id`、`version`、`config_schema_json`、`metric_schema_json`、`ui_schema_json` 非空且 JSON 可解析 → 否则 `incompatible{schema_invalid: <which>}`。
9. `kind` 在 `1..IL_KIND__MAX-1` 内；`capabilities` 不含未知位（`capabilities & ~(IL_CAP__MAX-1)` 必须为 0）。
10. `IL_CAP_NEEDS_ROOT` 置位时检查 `geteuid()==0`：不满足不拒载，只标记 `needs_root_unmet`，实例 `start()` 时返回 `IL_ERR_PERMISSION`。

宿主把 `il_host_v1{struct_size, abi_minor = IL_ABI_MINOR, ctx, ...}` 传给 `create`。宿主能力通过 `host->abi_minor` 与后续扩展字段表达：插件据此降级（例如宿主不支持 histogram → 改用多个 gauge，并在 `notify` 中说明）。

**拒绝必须带原因**：所有 `incompatible` / `load_error` 都出现在 `GET /api/v1/plugins` 中，前端展示为「不兼容」并给出原因，而不是像旧实现那样直接 `dlclose` 后静默消失。

## 4. 线程契约

| 函数 | 调用线程 | 可并发 | 允许的 host 调用 |
|------|----------|--------|------------------|
| `il_plugin_entry` | 任意（含多次） | 是 | 无 |
| `create` | management | 否（同插件串行） | `log`、`now_ns` |
| `configure` | management | 否 | `log`、`now_ns` |
| `start` | management | 否 | `log`、`now_ns`、`notify` |
| `step` | compute 或 blocking 子池 | **否**（同实例单在途） | `batch_*`（实例亲和）、`now_ns`、`log`、`notify` |
| `pause` | management | 否 | `log` |
| `stop` | management | 否 | `log`、`batch_commit`（最终 flush） |
| `destroy` | management | 否 | `log` |

规则：

1. **同一实例任意时刻最多一个在途 `step()`**，由调度器保证；插件不得为此加锁。
2. `step()` 可能在不同 worker 线程上被连续调用（不保证线程亲和），插件状态必须只经实例自身访问（单在途即安全）；若插件内部另建线程（如 eBPF ring 消费），必须自行管理生命周期，并在 `stop()` 内 join 完成。
3. 除 `batch_*` 外，其余 host 函数线程安全。`batch_*` 只在该实例的 `step()`/`stop()` 调用栈内有效，跨线程使用属未定义行为。
4. 插件不得在 `destroy()` 之后访问任何 host 函数或宿主指针。
5. 插件不得安装信号处理器、不得调用 `fork`、不得 `setuid`。

## 5. 生命周期语义

| 函数 | 前置状态 | 成功语义 | 失败语义 |
|------|----------|----------|----------|
| `create(host, cfg, &inst)` | Loaded | 返回 `IL_OK` 且 `*inst != NULL`；此后所有调用以 `inst` 为第一参数 | 返回错误码 + message；宿主不保留任何指针 |
| `configure(inst, cfg, dry_run=1)` | Created / Configured / Paused | **无副作用**校验：schema、语义、依赖（如 `/proc` 可读、bpffs 可挂） | 不改变当前生效配置 |
| `configure(inst, cfg, dry_run=0)` | Created / Configured / Paused / Running（需 `IL_CAP_HOT_RECONFIGURE`） | 原子切换；失败时保持旧配置继续运行 | 宿主回滚到 `applied_revision` |
| `start(inst)` | Configured | 资源就绪，允许被 `step()` | 返回错误；实例进 `Failed`，资源由宿主调用 `destroy` 回收 |
| `step(inst, budget_us, &flags)` | Running | 至少写入并提交 0 个或多个批次；`*flags` 置位见 §5.1 | 返回错误 → 记 `step_errors`；连续 `stall_limit` 次致命错误则停用 |
| `pause(inst)` | Running | 停止产生新数据；未提交批次由宿主 `abort` | 视为失败，走 `stop` 路径 |
| `stop(inst, timeout_ms)` | Running / Paused / Stopping | 撤销资源、join 内部线程、可做最后一次 `batch_commit` | 超时 → 记 `stop_timeout`，宿主仍继续 `destroy`（可能泄漏插件资源，进程存活优先） |
| `destroy(inst)` | Stopped / Failed | 释放实例；返回后宿主不再触碰 `inst` | 无返回值；插件不得在内部抛异常/长阻塞 |

### 5.1 `step()` 细节

- `budget_us` 是建议值（默认 300），插件应在到达前主动返回；返回后宿主计时。
- `*out_flags` 必须由插件写入（可为 0）。`IL_STEP_MORE` 一期被忽略并计入 `step_more_ignored`。
- **零数据是合法的**：`step()` 可以 `batch_begin` 后立即 `batch_commit`（空批次），或干脆不 `begin`，返回 `IL_OK`。采集不到数据（如 `/proc` 项缺失）应 `notify(IL_SEV_WARN)`，不要返回错误。
- 背压：`batch_begin`/`batch_*` 返回 `IL_ERR_BACKPRESSURE` 时，插件应放弃本步剩余写入、`batch_abort`，并可丢弃最旧数据；连续背压时应自行降频。
- 配额：`batch_series` 超过 `max_series_per_instance` 返回 `IL_ERR_QUOTA`，插件不得重试同一 series。

## 6. 热插拔屏障与 `dlclose` 判据

### 6.1 三层防线

1. **CallGuard**：每次跨 ABI 调用对实例 `in_flight` 做 `fetch_add(1, acq_rel)`，RAII 递减；卸载时先置 `unloading` 与 `generation++`，新调用直接被拒绝（返回 `IL_ERR_STATE`）。
2. **顺序约束**：`destroy()` 必须在 `in_flight == 0` 之后调用；`destroy` 自身不计入 `in_flight`（由 management 线程独占）。
3. **`cancel_all` 兜底**：卸载路径先调用 `host.cancel_all(instance)`，撤销该实例登记的所有 timer/fd/post 回调，返回后保证不再回调。插件即使忘记撤销，也不会把回调打到已销毁对象上。

### 6.2 卸载策略 `unload_policy`

| 值 | 行为 | 适用 |
|----|------|------|
| `auto`（默认） | 满足全部判据 → 真 `dlclose`；任一不满足 → 降级 quarantine | 生产默认 |
| `quarantine` | 只销毁实例，句柄驻留到进程退出 | 保守部署、可疑第三方库 |
| `strict` | 无条件真 `dlclose`（仍等 `in_flight==0`），失败不降级、记 `unload_failed` | CI 回归、开发期反复热更新 |

### 6.3 `auto` 模式的 `dlclose` 判据（全部满足才卸载）

| # | 判据 | 检查方式 |
|---|------|----------|
| C1 | 该 `.so` 的实例引用计数归零（无 `Created/Configured/Running/Paused/Stopping` 实例） | Catalog 内 `refcount == 0` |
| C2 | 已过宽限期 `unload_grace_ms`（默认 5000 ms），期间没有新实例创建 | 记录 `last_unref_ns`，用 Reactor 定时器回调复查 |
| C3 | 全部实例 `in_flight == 0` | `atomic` 读取 |
| C4 | `cancel_all` 已调用且返回（无登记回调） | 宿主内部登记表为空 |
| C5 | 无插件自建线程存活（插件声明 `IL_CAP_PUSH_EMIT` 或有内部线程时，以 `stop()` 成功返回为准） | `stop()` 返回 `IL_OK` 且未超时 |
| C6 | 没有宿主侧持有的插件对象：batch 已全部 commit/abort，无未释放 arena 引用 | BatchBuilder 引用计数为 0 |
| C7 | 未超过 `max_quarantined` 限制（避免映射无限增长） | 计数检查 |

判据 C1–C6 全绿 → `dlclose` 一次，记 `unload_result=dlclosed`。任一不满足：

- 记 `unload_result=quarantined` 与具体原因位（`quarantine_reason` 位掩码对应 C1..C7）；
- 句柄进 quarantine 列表，**不再尝试 dlclose**，直到进程退出；
- quarantine 数量超过 `max_quarantined`（默认 32）时 `notify(IL_SEV_WARN, "quarantine_full")` 并拒绝新的 `load`（需要重启或改用 `strict`）。

**为什么默认 `auto` 而不是直接 quarantine**：monitor 场景插件库只有几 MB，quarantine 的真正代价是「反复热更新时映射无限增长」和「无法在运行时修复已加载的库」。`auto` 在满足全部安全判据时才真卸载，既拿到热更新的收益，又不会在可疑情况下冒险；失败自动降级，不会把进程带崩。代价是：`dlclose` 后残留线程/TLS 析构/`__cxa_atexit` 触发的 use-after-unmap 是实践中最难复现的崩溃源，必须靠 CI 用 ASAN 回归（见 06 §5）。

### 6.4 卸载流程（`auto`）

```
1. 标记 instance.state = Quiescing；generation++
2. 撤销触发源：scheduler 移除该实例的所有 timer；host.cancel_all(instance)
3. 等待 in_flight == 0（条件变量 + step_timeout_ms 超时）
4. stop(inst, timeout_ms) —— 允许最终 flush
5. destroy(inst)；inst = nullptr
6. Catalog 移除实例；rev 递增；向 WS 推 EVENT(instance_removed)
7. so.refcount--
8. if refcount == 0: 记录 last_unref_ns，投递 grace 定时器（unload_grace_ms）
9. grace 到期：复查 C1..C7；满足则 dlclose；否则 quarantine + 原因位
```

## 7. 加载事务与失败回滚

加载是**事务式**的：Catalog 只在最后一步发布新快照，中途任何失败都不改变前端可见状态。

| 步 | 动作 | 失败时的回滚动作 |
|----|------|------------------|
| 1 | `dlopen(RTLD_NOW\|RTLD_LOCAL)` | 无（句柄未获得）→ `Failed{dlopen}` |
| 2 | 版本/结构体/函数指针/schema 校验（§3） | `dlclose`（此时无实例，安全）→ `Incompatible{原因}` |
| 3 | 分配 `SoHandle`（引用计数 1）、登记路径与 `(id, abi_major, version)` | 无 |
| 4 | `create(host, cfg, &inst)` | 失败 → 释放 `SoHandle`（refcount 0，句柄可 dlclose）→ `Failed{create}` |
| 5 | `configure(inst, cfg, dry_run=1)` | 失败 → `destroy(inst)` → 释放句柄 → `Failed{config}` |
| 6 | `start(inst)`（若 `desired_state=Running`） | 失败 → `destroy(inst)` → 释放句柄 → `Failed{start}` |
| 7 | 向 Catalog 提交新快照（原子替换 `shared_ptr`） | 不会失败 |
| 8 | 推 WS EVENT(`catalog_changed`)、写 operation 结果 | 不会失败 |

原则：

- 第 1–6 步失败时，**Catalog 快照不变**，前端只看到新增的 `load_error` 条目；
- 失败句柄同样按 `unload_policy` 处理：`auto` 下 refcount 归零后走 grace 流程，可在 5 s 后真正卸载重试；
- 同一 `(id, abi_major, version)` 的并发 `load` 请求由 operation 序列化，不并发 `dlopen`。

## 8. ABI 演进规则

1. **结构体只允许尾部追加字段**。宿主读插件结构体时按 `struct_size` 截断；老插件读新宿主时，用 `host->struct_size` 判断字段是否存在。
2. **枚举只增不改**，删除的值保留空位；每个枚举以 `_MAX` 哨兵结尾；发布新值前先确认旧宿主会把它当未知位拒绝（能力位）或忽略（状态枚举）。
3. **边界不出现 C++ 类型、异常、`std::string`、`std::function`、虚函数、RTTI**。由 CI 的 `abi_boundary_check` 检查（`src/abi` 不允许 include `<string>`/`<vector>` 等）。
4. **所有字符串是 `(ptr, len)`**，不要求 NUL 结尾；生命周期归提供方：host 传入的串只在本次调用内有效，插件若要保存必须自行拷贝。
5. **所有权对称**：`create`/`destroy`、`batch_begin`/`commit|abort` 必须成对。
6. **版本语义**：`IL_ABI_MAJOR` 变化 = 破坏性（拒绝异 major）；`IL_ABI_MINOR` 增加 = 兼容追加（允许异 minor，按 `struct_size` 取交集）。插件自身 semver 与 ABI 版本独立。
7. **插件必须通过 conformance 套件才允许进入 Catalog**（CI 强制，见 §9）。
8. **新增函数指针只能出现在插件结构体尾部**；若需新增 host 服务，追加到 `il_host_v1` 尾部并提升 `abi_minor`，插件必须检查 `host->struct_size` 后再调用。

## 9. conformance 契约清单

`//src/testkit:conformance_test` 以插件 `.so` 为目标运行，每项独立用例，全绿才允许合入。CI 用 `bazel test //src/plugins/...:conformance_test` 强制。

| # | 用例 | 断言 |
|---|------|------|
| K1 | 导出符号唯一 | `nm -D --defined-only` 全段（不区分 T/D/R/B/W）按符号名去重后，只有 `il_plugin_entry` 一个；命令见 [06 §3](06-engineering.md) |
| K2 | 描述符自洽 | `struct_size ≥ 必需字段偏移`；`abi_major == 1`；7 个函数指针非空 |
| K3 | schema 可解析 | 三个 JSON 均为合法 JSON，且 `config_schema_json` 是合法 JSON Schema 2020-12 |
| K4 | 能力位合法 | 不含未知位；`IL_CAP_PROFILE` 置位时允许（v1.0 无写入 API） |
| K5 | 生命周期顺序 | `create → configure(dry=1) → configure(dry=0) → start → pause → start → stop → destroy` 全部返回 `IL_OK` |
| K6 | 非法顺序被拒绝 | `step` 在 `start` 之前、`start` 在 `configure` 之前返回 `IL_ERR_STATE` |
| K7 | `configure(dry_run=1)` 无副作用 | 调用前后 `metric_schema_json` 与已产生的 series 集合不变 |
| K8 | 破坏性配置被拒绝 | 提供非法 JSON / 越界字段时返回 `IL_ERR_CONFIG`，旧配置仍生效 |
| K9 | `step` 幂等性 | 连续两次 `step` 不产生重复 series，不泄漏 arena |
| K10 | 背压返回正确 | arena 上限设为 1 KiB 时，写满后返回 `IL_ERR_BACKPRESSURE`，且不崩溃 |
| K11 | 配额返回正确 | 超过 `max_series_per_instance` 时返回 `IL_ERR_QUOTA` |
| K12 | 零数据合法 | 采集不到数据时 `step` 返回 `IL_OK` 且计数 `notify` 至少一条 WARN |
| K13 | 停止后无回调 | `stop` 返回后 1 s 内不再调用任何 host 函数（FakeHost 断言） |
| K14 | 卸载后可重载 | `auto` 策略下连续 100 次 `load → unload` 无崩溃、无映射增长 |
| K15 | 时间戳单调 | 同一 series 的 `ts_ns` 非递减 |
| K16 | 不装信号/不 fork | 静态检查 + 运行时 `strace -f -e trace=clone,fork,vfork` 观察（仅 cpu_proc） |
| K17 | 权限不足正确降级 | 非 root 下 `cpu_ebpf` 返回 `IL_ERR_PERMISSION` 并 `notify`，不伪报成功 |

## 10. 最小插件骨架（C99）

```c
#include "src/abi/il_plugin.h"

typedef struct { const il_host_v1* host; uint32_t series_cpu; } cpu_proc_inst;

static il_status cp_create(const il_host_v1* host, il_str cfg, void** out) {
  (void)cfg;
  cpu_proc_inst* inst = (cpu_proc_inst*)calloc(1, sizeof(*inst));
  if (!inst) return (il_status){IL_ERR_INTERNAL, {"oom", 3}};
  inst->host = host;
  *out = inst;
  return il_ok();
}

static il_status cp_step(void* p, uint32_t budget_us, uint32_t* flags) {
  cpu_proc_inst* inst = (cpu_proc_inst*)p;
  (void)budget_us;
  *flags = 0;
  void* batch = NULL;
  il_status st = inst->host->batch_begin(inst->host->ctx, inst, 64 * 1024, &batch);
  if (st.code != IL_OK) return st;

  il_str keys[1] = {{"cpu", 3}};
  il_str vals[1] = {{"total", 5}};
  st = inst->host->batch_series(inst->host->ctx, batch, (il_str){"cpu.usage", 9},
                                keys, vals, 1, IL_TYPE_GAUGE, &inst->series_cpu);
  if (st.code != IL_OK) { inst->host->batch_abort(inst->host->ctx, batch); return st; }

  const uint64_t ts = inst->host->now_ns(inst->host->ctx);
  inst->host->batch_append_gauge(inst->host->ctx, batch, inst->series_cpu, ts, 12.5);
  return inst->host->batch_commit(inst->host->ctx, batch);
}

static il_status cp_noop(void* p) { (void)p; return il_ok(); }
static void      cp_destroy(void* p) { free(p); }

static const il_plugin_v1 kDesc = {
  sizeof(il_plugin_v1), IL_ABI_MAJOR, IL_ABI_MINOR,
  IL_KIND_SOURCE, IL_CAP_PULL_STEP,
  {"cpu_proc", 8}, {"CPU (/proc)", 11}, {"1.0.0", 5},
  {"{}", 2}, {"{\"metrics\":[]}", 14}, {"{\"panels\":[]}", 12},
  cp_create, cp_configure, cp_start, cp_step, cp_noop /*pause*/, cp_stop, cp_destroy
};

const il_plugin_v1* il_plugin_entry(void) { return &kDesc; }
```

> 骨架只为说明调用形态，省略了 `configure/start/stop` 的实现与错误处理。真实 `cpu_proc` 见 `src/plugins/cpu_proc/`。

## 11. 未覆盖与待验证

- **V6（待验证）**：`auto` 策略下 `dlclose` 在 glibc 2.31（Ubuntu 20.04）上对 TLS/`__cxa_atexit` 的实际行为，需用 ASAN 10 000 次循环实测；若失败率高，默认值应改回 `quarantine`（需裁决）。
- **V7（待验证）**：`batch_begin` 的 `max_bytes` 与调度器 `step_budget_bytes` 的双重限额在嵌套使用（事件 + 指标混写）时的实际峰值内存。
- 未覆盖：插件签名校验、插件沙箱、ABI v2 的进程隔离形态（只保留设计方向）。

## 实现状态（2026-11-26）

> 口径：`src/abi` 与 `src/plugin` 已实现并通过单测（`//src/abi:c99_syntax_test`、`//src/abi:cpp17_syntax_test`、`//src/plugin:plugin_test`、`//src/plugin:host_services_test`）。**没有任何真实插件**（`src/plugins` 不存在），因此所有验证都跑在 `src/testkit` 的 fixture `.so` 上。标「工作区未提交」的条目属于 `fix-core` 正在进行的改动。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §2 头文件 | 完整 ABI v1：错误码、`il_str`、能力位、step 标志、`kind`、`value_type`、`il_host_v1`、`il_plugin_v1`、唯一导出 `il_plugin_entry` | `src/abi/il_plugin.h:21-166`；`//src/abi:il_plugin` |
| §2 跨语言可用 | 同一头文件分别以 `-std=c99` 与 `-std=c++17` 编译通过（编译期测试，无运行时断言） | `src/abi/c99_syntax_test.c`、`src/abi/cpp17_syntax_test.cc` |
| §3 版本协商 1–6 步 | `dlopen` → `dlsym` → 入口判空 → `struct_size` 下限（`offsetof(destroy) + sizeof`）→ `abi_major` 相等 → 取 `min(struct_size, sizeof)` 拷贝 | `src/plugin/loader.cc:86-135`、`:196-235` |
| §3 版本协商 7–9 步 | 七个函数指针逐个判空、三个 schema 非空与 JSON 合法、`kind`/`capabilities` 合法性 | `src/plugin/loader.cc:86-160`；`src/plugin/schema.cc` |
| §3 第 10 步 `needs_root` | `geteuid()==0` 判定，置 `needs_root_unmet`，不拒载 | `src/plugin/loader.cc:219`、`src/plugin/lifecycle.cc:137-144` |
| §3 拒绝带原因 | 所有拒载都写 `CatalogEntry::reason` 并进入 `load_errors` | `src/plugin/catalog.cc:11-36` |
| §4 线程契约 | management 车道带线程断言；`step` 单在途由 `Lifecycle` 的 `in_flight` 与调度器 CAS 双重保证 | `src/plugin/loader.h:86-88`、`src/plugin/lifecycle.h:36`、`src/core/lifecycle.h:11-35` |
| §5 生命周期语义 | `configure(dry=1/0)`、`start`、`pause`、`stop`、`destroy` 的状态校验与错误传播 | `src/plugin/lifecycle.cc:98-235` |
| §5.1 `step` 细节 | `IL_STEP_MORE` 计 `step_more_ignored`；零数据合法；背压/配额错误按 ABI 返回 | `src/plugin/lifecycle.cc:264`、`src/data/batch_builder.cc` |
| §6.1 三层防线 | `in_flight` 计数 + `generation` 失效 + `cancel_all` 兜底（`HostServices::cancel_all`） | `src/plugin/host_services.h:25`、`src/plugin/host_services.cc` |
| §6.2/6.3 卸载策略 | `auto`/`quarantine`/`strict` 三模式；C1–C7 判据映射为 `QuarantineReason` 位掩码；`max_quarantined` 上限 | `src/plugin/unload_policy.h:8-45`、`src/plugin/unload_policy.cc:5-35`；`src/plugin/loader.h:15-19` |
| §6.3 C6（arena 归零） | 用 `weak_ptr` 观察 arena 生命周期，`arenas_released` 由是否全部过期决定 | `src/plugin/loader.cc:365-366`、`:394-399`（工作区未提交） |
| §6.4 卸载流程 1–6 步 | 置 `Quiescing` → `generation++` → 等 `in_flight==0` → `stop` → `destroy` → Catalog 移除 | `src/plugin/lifecycle.cc:200-235`、`src/plugin/loader.cc:330-360` |
| §7 加载事务 | `dlopen`/校验/`create`/`configure`/`start` 失败时按步回滚并保留 Catalog 快照 | `src/plugin/loader.cc:196-320` |
| §9 部分一致性用例 | 加载/卸载 1 000 次循环并断言映射已释放（`kStrict`）、arena 保留触发 quarantine 与释放后重试 | `src/plugin/plugin_test.cc:355-380`、`:382-430` |

### 未实现

| 条目 | 归属 | 阻塞原因 |
|------|------|----------|
| **conformance 套件 K1–K17** | 待 M4 | `//src/testkit` 只有 `fake_host_test`，没有 `conformance_test` 目标，也没有 K1–K17 的逐项用例；`src/plugins` 不存在，套件无被测对象 |
| K1 导出符号检查进 CI | 待 M4 | 命令已在 06 §3 定义，但 `//src/plugins/...` 为空，CI 里没有可跑的目标 |
| §6.4 第 8–9 步的宽限期定时器 | 待 M4 | `Loader::next_deadline_ns()` 已提供（`src/plugin/loader.h:51`），但除单测外**无调用方**；把到期时间挂到 Reactor 定时器的编排不存在 |
| 调度触发源撤销（§6.4 第 2 步 `scheduler 移除该实例的所有 timer`） | 待 M4 | 需要「实例 → timer 集合」的反向索引，`TimerService` 只有 `Cancel(TimerId)`；宿主侧编排未接线 |
| 回调撤销的 Reactor 侧落地 | 待 M4 | `HostServices::Hooks::cancel_all` 已定义并被 `Lifecycle` 调用，但没有生产实现去真正 fence timer/fd/post |
| 批次消费队列 | 待 M4/M5 | `Hooks::batch` sink 已提供，生产侧只有测试 lambda；没有把 `Batch` 投递给 Aggregator 的队列 |
| §7 第 8 步 WS 通知 | 待 M5 | 依赖 `src/server` |
| **V7（峰值内存）** | 未实测 | 见 §11 |
| **V6（`dlclose` 长循环）** | 未实测 | 现有回归是 1 000 次 `kStrict` 循环，不是 10 000 次 ASAN 循环；V6 仍待验证 |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| 卸载回归规模 | §11 与 [06 §6](06-engineering.md) 写「ASAN 10 000 次」 | 仓库内现有用例是 1 000 次 `kStrict` 循环（`plugin_test.cc:368`），非 ASAN、非 10 000 次 | 待 M4 补 ASAN 长循环任务；文档数字暂不改口，按未实测对待 |
| 宽限期判定 | §6.3 C2「用 Reactor 定时器回调复查」 | 宽限期是**惰性判定**：只在 `collect()` 被调用时比较 `last_unref_ns + unload_grace_ms`；没有主动定时器 | plugin 层与 M4 的接线方；接口已留 `next_deadline_ns()` |
| quarantine 的降级粒度 | §6.3「任一不满足即 quarantine，不再尝试 dlclose」 | 实现区分「永久原因」与「arena 未释放」：后者在引用全部释放后可由 `collect()` 重试卸载 | plugin 层；该行为更宽松，需在 04 的运维文档中说明 |
| 同一插件串行 `dlopen` | §7「同一 `(id, abi_major, version)` 的并发 `load` 由 operation 序列化」 | operation 层不存在（`src/server`），当前靠 `Loader` 的 management 线程断言保证串行 | 待 M5 |
| `IL_CAP_PROFILE` 置位 | §9 K4「允许，v1.0 无写入 API」 | 加载时打一条 `IL_LOG_WARN`（`src/plugin/loader.cc:226-228`），不拒载 | 与文档一致，仅记录在案 |
