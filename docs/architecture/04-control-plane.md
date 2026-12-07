# 04 · 控制面（REST + WS 服务端）

> 读者：实现 `src/server` 的工程师、调用 REST 的前端与脚本作者。
> 前置：[01-runtime.md](01-runtime.md) 的生命周期状态机、[03-data-model.md](03-data-model.md) 的 WS 帧格式。
> 本文定义资源模型、operation 语义、并发控制、配置校验与目录扫描；HTTP/WS 栈为 Boost.Beast + asio。

## 1. 传输栈

| 项 | 决策 |
|----|------|
| 库 | Boost.Beast（HTTP/WebSocket）+ Boost.Asio，BCR `boost.beast` 1.90.0 |
| io_context | **单例**，HTTP 与 WS 共用；`runtime.server_threads`（默认 2）个线程跑 `io_context.run()` |
| HTTP 版本 | HTTP/1.1，`Connection: keep-alive`；不做 HTTP/2 |
| WS | RFC 6455，二进制帧；**每连接一个 asio strand + 单在途 `async_write`**，不占独立线程 |
| 写队列 | 自管：每连接 `deque<Frame>`，受 `ws_queue_bytes` / `ws_queue_frames` 双限额约束 |
| 背压来源 | 不依赖 Beast 内部缓冲；`async_write` 完成后才从队列取下一帧 |
| 请求上限 | 请求体 ≤ 1 MiB，头部 ≤ 16 KiB；超限 413 |
| 超时 | 读超时 15 s，写超时 15 s；WS 心跳 5 s，15 s 未回 PONG 关闭 |

HTTP/WS 传输库的备选与取舍见 [ADR-002](../../.agents/notes/implemented/architecture/2026-11-26-adr-002-beast-asio-transport.md)。

**线程归属**：HTTP handler 运行在 server 线程，**不得**直接触碰 Scheduler/Catalog 内部状态；所有变更请求封装为命令投递给 management 线程，handler 只返回 202 + operation id。默认线程总数为 9（Reactor 设计车道未启动，见 [01 §2](01-runtime.md)）。

## 2. REST 资源表

Base：`http://127.0.0.1:8090/api/v1`（顶层 `listen` 可配）。

### 2.1 健康与元信息

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/health` | — | `200 {status:"ok"\|"degraded"\|"shutting_down", version, uptime_s, instances:{running,paused,failed}, ws_clients}` | — |
| GET | `/plugins` | `?state=` 可选过滤 | `200 {plugins:[{id, version, abi_major, abi_minor, kind, capabilities, state, load_error?, path, mtime}]}` | — |
| GET | `/plugins/{id}` | `?version=` 可选 | `200 {id, version, display_name, kind, capabilities, config_schema, metric_schema, ui_schema, state, instances:[...]}` | 404 `plugin_not_found` |
| POST | `/plugins/{id}:load` | `{version?, path?}` + `Idempotency-Key` | `202` + `Location: /api/v1/operations/{op}` | 404 `plugin_not_found`、409 `operation_in_flight`、422 `incompatible` |
| POST | `/plugins/{id}:unload` | `{version?, force?}` + `Idempotency-Key` | `202` + `Location` | 404、409 `plugin_has_instances`（未 force 时） |

### 2.2 功能（features）

用户入口。一期 `feature.id == plugin_id`（1:1），响应保留 `instances[]` 数组以便二期 1:N。Feature 管理自己的启停意图、配置及所属实例。独立实例通过实例资源创建；元数据唯一真相是插件描述符的 `ui_schema_json`，`illuminator.yaml` 的 `features:` 段只做覆盖（`default_config`/`enabled`/`group`/`icon`/`order`）。

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/features` | — | `200 {catalog_revision, features:[{id, plugin_id, plugin_version, title, group, icon, order, state, desired_enabled, available, availability{can_enable,reason_code,message}, needs_root_unmet, default_config, config, revision, config_schema, ui_schema, summary, instances[], active_operation, error}]}` | — |
| GET | `/features/{id}` | — | `200` 单条结构 | 404 `feature_not_found` |
| POST | `/features/{id}:enable` | `{config?}` + `Idempotency-Key` | 新建：`202` + `Location` + `X-Instance-Id`；已启用且配置未变：`200` + Feature（**无 Location**） | 404、409 `operation_in_flight`、409 `permission_required`、422 `schema_validation_failed` / `incompatible`、429 |
| POST | `/features/{id}:disable?purge=0\|1` | — + `Idempotency-Key` | `202` + `Location`；已禁用且未 purge：`200` | 404、409 `operation_in_flight` |
| PATCH | `/features/{id}` | `{config, revision}` + 头 `If-Match: "rev-N"` | `202` + `Location` | 404、409 `revision_conflict`、412 `precondition_failed`、422 |

- `state ∈ disabled | enabling | enabled | disabling | failed`；`enabling`/`disabling` 由在途 operation 推导，不单独持久化；`availability` 与 `available` 同源（`can_enable == available`），`reason_code ∈ permission_required | file_missing | incompatible | load_error`。
- enable 加载插件，分配并绑定功能实例，再启动采集。首选 ID 为 feature ID，已占用时尝试 `feature-<id>` 及其编号后缀。客户端读取 `X-Instance-Id` 或 `instances[]` 获取实际实例 ID。实例快照用 `owner_feature` 表达显式归属，独立实例该字段为 `null`。
- disable 停止并销毁所属实例，保留已生效配置及 revision。`purge=1` 额外卸载插件并清除已保存配置，revision 仍单调递增。
- 幂等与并发：同 key 同请求返回原 operation（`200` + `Idempotent-Replayed: true`）；同 key 不同内容 `409 idempotency_key_reuse`；同一 feature 有在途 operation 时 `409 operation_in_flight` 并附已有 operation。

### 2.3 实例

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/instances` | `?plugin=` 可选 | `200 {instances:[{id, plugin_id, version, state, desired_state, applied_revision, desired_revision, priority, band, config, stats:{step_us_ewma, step_overruns, dropped_*, series_count, stalled_count}}]}` | — |
| POST | `/instances` | `{plugin_id, instance_id?, config, desired_state:"running"\|"paused", priority?}` + `Idempotency-Key` | `202` + `Location` + 头 `X-Instance-Id` | 404 `plugin_not_found`、409 `instance_exists`、422 `schema_validation_failed` |
| GET | `/instances/{id}` | — | `200` 同单条结构 | 404 `instance_not_found` |
| PATCH | `/instances/{id}` | `{config?, desired_state?, revision}` + 头 `If-Match: "rev-N"` | `202` + `Location` | 404、409 `revision_conflict`、412 `precondition_failed`、422 |
| DELETE | `/instances/{id}` | — + `Idempotency-Key` | `202` + `Location`（排空后移除） | 404、409 `operation_in_flight` |

### 2.4 操作与查询

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/operations/{id}` | — | `200 {id, kind, target, state, from_rev, to_rev, error?, created_at, started_at?, finished_at?}` | 404 `operation_not_found` |
| GET | `/operations` | `?state=&limit=` | `200 {operations:[...]}`（最近 200 条） | — |
| GET | `/metrics` | `?instance=&metric=&from=&to=&step=&max_points=` | `200 {series:[{series_id, instance, metric, labels, unit, type, points:[{t,min,max,avg,last,count}]}]}` | 400 `invalid_query`、404 `series_not_found` |
| GET | `/catalog/series` | `?instance=&metric=&limit=` | `200 {series:[{instance, series_id, metric, labels, unit, type, first_ts, last_ts, points}]}` | — |
| GET | `/config` | — | `200` 生效中的宿主配置（脱敏） | — |
| POST | `/shutdown` | `{}` | `202` + `Location` | 409 `already_shutting_down` |

### 2.5 统一响应约定

- Content-Type：成功 `application/json`；错误 `application/problem+json`（RFC 7807）；
- 错误体：`{type, title, status, detail, instance?, errors?:[{path, message}], current_revision?}`；
- 时间：全部 ISO-8601 UTC（`2026-11-26T03:20:00Z`），毫秒精度；
- 所有变更类请求的响应头包含 `X-Request-Id`，与日志的 request id 一致。

API 响应使用 `Cache-Control: no-store`，客户端轮询直接读取当前操作状态。幂等重放的 `200` 带原操作的 `Location`，首次和重放请求通过同一个操作资源跟踪结果。

### 2.6 错误码表

| HTTP | `type` | 触发场景 |
|------|--------|----------|
| 400 | `invalid_argument` | 请求体不是合法 JSON、缺必填字段 |
| 404 | `not_found` | `plugin_not_found` / `instance_not_found` / `operation_not_found` |
| 409 | `conflict` | `revision_conflict`、`operation_in_flight`、`instance_exists`、`plugin_has_instances` |
| 412 | `precondition_failed` | `If-Match` 与当前 `applied_revision` 不一致 |
| 413 | `payload_too_large` | 请求体 > 1 MiB |
| 422 | `schema_validation_failed` | 配置不满足 JSON Schema 或语义校验；`incompatible` |
| 429 | `too_many_requests` | operation 队列超过 `server.max_pending_ops`（默认 64） |
| 500 | `internal` | 未预期异常（只在宿主 bug 时出现） |
| 503 | `unavailable` | `shutting_down=true` 时的非 health 请求 |

## 3. Operation 状态机

```
                 ┌─────────┐
     POST ──────▶│ pending │
                 └────┬────┘
                      │ management 取出
                      ▼
                 ┌─────────┐   取消/超时/关闭   ┌───────────┐
                 │ running │──────────────────▶│ cancelled │
                 └────┬────┘                   └───────────┘
            成功      │      失败
        ┌─────────────┴────────────┐
        ▼                          ▼
  ┌───────────┐              ┌──────────┐
  │ succeeded │              │  failed  │
  └───────────┘              └──────────┘
```

字段：`{id, kind, target, state, from_rev, to_rev, error:{code,message}, created_at, started_at, finished_at, idempotency_key}`。

| kind | target | 语义 |
|------|--------|------|
| `plugin_load` | plugin id | dlopen + 校验 + 进 Catalog |
| `plugin_unload` | plugin id | 按 `unload_policy` 卸载句柄 |
| `instance_create` | instance id | create + configure + start |
| `instance_update` | instance id | configure（或 pause/start）切到 `to_rev` |
| `instance_delete` | instance id | stop + destroy + 释放句柄引用 |
| `feature_enable` | feature id | 确保插件 loaded + 以 feature_id 为实例 id 创建并启动 |
| `feature_update` | feature id | 映射到实例 configure/pause/start；实例不存在时只保存配置 |
| `feature_disable` | feature id | stop + destroy；`purge` 时再 unload 并删配置 |
| `shutdown` | global | 优雅关闭 |

规则：

- operation 由 management 线程**串行**执行（一次一个），保证 Catalog 变更有序、`dlopen` 不并发；
- 每个 operation 有超时：`plugin_load/unload` 30 s，`instance_*` 10 s，超时转 `failed{timeout}` 并记录已完成步骤；
- operation 记录保留最近 200 条，超出按 FIFO 淘汰（内存有界）；
- 实例状态变更同时写入 operation 与 WS EVENT，两个通道信息一致（同一事件源）。

### 3.1 删除的异步数据清理与超时可观测性（2026-11-28 修正）

- `DELETE /instances/{id}` 与 feature disable 在 management 线程完成停止、销毁及 stream tombstone 发布后即可成功；不得等待 L1 批队列或 retention 清理。REST metrics、字典及 WS 发布立即过滤退役 stream，已排队旧批次会丢弃并计入 `health.dropped_retired_batches`，不会在删除后重新出现。
- retention 与只读指标快照由 L1 优先异步清理；`health.pending_cleanups` 表示尚待物理释放的清理项。stream_id 进程内不复用，因此异步释放不会误删下一次运行的数据。L1 发布有界 typed raw 记录，JSON 在 HTTP 查询时构建，避免每个批次重建全量历史 JSON。
- operation 的读取、列表及提交入口均推进 deadline。pending 超时直接变为 `failed{timeout}`，不会再执行；running 超时在 native 调用返回前即可观察到 `failed{timeout, execution_pending:true}`。执行仍未返回时保留 target 占用，同 target 重试仍返回 409；实际返回后更新 `execution_pending:false` 与 `completed_at`，但不得把 timeout 改写为 succeeded。生命周期与应用版本仍以实际快照为准。
- native DSO 同步函数无法安全强制中断；上述机制保证超时可观测，不等于强制终止 native 调用。数据清理本身不再阻塞 management。

## 4. 幂等与并发控制

### 4.1 幂等

- 所有 `POST`/`PATCH`/`DELETE` 接受 `Idempotency-Key: <uuid>`；
- 同一 key 在 `server.idempotency_ttl_s`（默认 60 s）内重复提交 → 返回**同一** operation（`200` + 相同 `Location`，响应头 `Idempotent-Replayed: true`），不产生第二个实例；
- 同一 key 但请求体不同 → `409 idempotency_key_reuse`；
- 幂等记录与 operation 记录合计上限 200 条，满时新请求 `429 too_many_requests`；
- key 只在内存中保存（进程重启后失效），符合「前端重试」的使用场景。

### 4.2 双版本（desired / applied）

| 版本 | 含义 | 递增时机 |
|------|------|----------|
| `desired_revision` | 用户最后一次成功提交的配置版本 | PATCH 校验通过、写入 desired 配置时 |
| `applied_revision` | 插件实例当前实际生效的版本 | `configure(dry_run=0)` 或 `start()` 成功返回后 |

- 两者不等即表示「有变更未应用」，REST 与前端都显示 `pending_revision`；
- 功能的 `revision` 和 `config` 表示当前生效版本与配置。通过功能或其所属实例更新时共享同一基线，停用后仍保留。禁用状态下的功能 PATCH 更新下一次启用使用的配置。功能响应另提供 `desired_revision` 和 `desired_config`。
- **Resume 失败也要递增 `applied_revision`**：配置已写入实例，只是运行状态是 `Failed`；状态与版本分离上报，避免前端无限重试同一配置；
- **接收时与执行时各校验一次**：PATCH 入口校验一次（快速失败），management 线程执行前再校验一次（防止提交后配置 schema 变化或实例状态变化）。

### 4.3 冲突处理

```
PATCH /instances/cpu0
If-Match: "rev-7"
{"config": {...}, "revision": 7}

当前 applied_revision == 7  → 接受，202
当前 applied_revision == 9  → 412 precondition_failed
                              {current_revision: 9, diff: {...}}
body.revision 与 If-Match 不一致 → 400 invalid_argument
两者都缺 → 409 conflict（强制客户端显式指定基线）
```

- `If-Match: *` 表示「无论如何覆盖」，仅允许在 `?force=1` 时使用（供运维脚本）；
- 冲突响应体带当前配置与用户提交配置的 **JSON diff**（顶层字段差异），前端直接渲染为「配置已被他人修改」。

### 4.4 并发上限

- 同时 pending 的 operation ≤ `server.max_pending_ops`（默认 64），超出 429；
- 操作按资源类型及 ID 占用。同一功能和其所属实例的写操作共享占用，启用请求同时占用待创建的实例 ID。同名独立实例使用单独的资源入口。管理线程执行前重新比较 revision，实例命令同时核对 stream ID。

## 5. 配置校验：三处一致

同一个 validator 实现，三处调用，结果必须一致：

| 处 | 实现 | 失败表现 |
|----|------|----------|
| 前端表单 | 用 `config_schema_json` 生成表单（react-hook-form + zod），提交前校验 | 字段级错误提示，不发出请求 |
| REST 入口 | `POST/PATCH` handler 用宿主 validator 校验 | `422 schema_validation_failed` + `errors:[{path,message}]` |
| `configure(dry_run=1)` | 插件自己用同一份 schema 再校验一次（或直接信任宿主已校验，但必须对语义规则负责） | `IL_ERR_CONFIG` → operation `failed{config}` |

- **schema 版本一致性**：前端拿到的 `config_schema_json` 与 REST 校验使用同一份（来自同一个 Catalog 快照，带 `plugin version`）；快照更新时 WS EVENT 通知前端重新拉取；
- **语义校验不可省**：JSON Schema 只能表达结构约束；跨字段规则（如 `interval_ms` 必须整除 `window_ms`）由插件在 `configure` 内实现，错误信息经 `il_status.message` 返回，前端展示在表单顶部；
- **宿主全局配置**（端口、插件目录、线程数、预算）用独立的内置 schema 校验，不走插件 schema；失败时进程拒绝启动并打印具体字段。

### 5.1 配置文件

**本章是配置 schema 的唯一真相**；其他文档只引用本节。实现侧副本是仓库根 `illuminator.yaml.example`（示例；复制为 `illuminator.yaml` 后使用，后者已 gitignore），两份字段必须逐项一致。运行时变更**只在内存生效**，`--persist` 本轮**未实现**（传入返回退出码 2），重启后按 YAML 恢复。

```yaml
# HTTP 与 WS 共用监听地址（顶层键，不在 server: 下）
listen: 127.0.0.1:8090

# 插件目录：按顺序扫描 *.so，符号链接按 realpath 去重
plugin_dirs:
  - ./plugins
  - /usr/lib/illuminator/plugins
plugin_glob: "*.so"            # 目录扫描匹配模式，默认 *.so

# 线程池规模：与插件实例数量无关
runtime:
  compute_threads: 2           # 执行非阻塞 step
  blocking_threads: 2          # 只执行声明了 IL_CAP_BLOCKING_STEP 的插件
  server_threads: 2            # HTTP/WS 的 io_context 线程；WS 连接不额外占线程

# 调度器：协作式预算与超时巡检；同 tick 到期定时器合并为一次批量投递
scheduler:
  step_budget_us: 300
  step_budget_bytes: 65536
  step_timeout_ms: 3000
  misfire_policy: fire_once    # fire_once | skip | backfill
  stall_limit: 3               # 连续超时次数达到即请求 stop
  quarantine_after: 6          # 连续超时次数达到即请求 quarantine

# 背压：三级限额（记录数 / 单实例字节 / 进程全局字节）
backpressure:
  max_records: 20000
  max_bytes: 4194304           # 4 MiB，单实例未消费批次
  max_global_bytes: 67108864   # 64 MiB，进程内所有实例共享

# 插件库装载策略
plugins:
  unload_policy: auto          # auto | quarantine | strict
  unload_grace_ms: 5000
  max_quarantined: 32

# 数据：基数保护与保留
data:
  max_series_per_instance: 20000
  max_series_total: 200000
  retention_points: 600
  rollup_windows: [1, 10, 60]

# 服务端发送队列与操作语义
server:
  ws_queue_bytes: 4194304
  ws_queue_frames: 2000
  idempotency_ttl_s: 60
  max_pending_ops: 64

# 日志：stderr 始终开启；file 为可选附加 sink（不配置则只写 stderr）
logging:
  level: info
  # file: /var/log/illuminator/illuminator.log   # 16 MiB 轮转，保留 5 份

# 功能开关：/api/v1/features 是用户入口；这里只声明默认勾选与展示覆盖。
# feature id 对应插件描述符里的 id；enabled 仅决定启动时是否自动启用。
features:
  cpu_proc:
    enabled: false             # UI 勾选后启用；取消后停止并销毁本次运行实例
    group: system
    icon: cpu
    order: 10
    default_config:
      interval_ms: 1000
      per_cpu: true
      raw_per_cpu: false

# 高级入口：也可直接创建实例；feature 启用的实例与这里创建的实例同构。
instances: []
```

字段说明（只列容易误读的部分）：

| 字段 | 语义 |
|------|------|
| `listen` | 顶层键，HTTP 与 WS 共用；不是 `server.listen` |
| `runtime.server_threads` | 跑 `io_context.run()` 的线程数；不在 `server:` 段下 |
| `plugin_glob` | 目录扫描的匹配模式，默认 `*.so`；未配置时按默认值 |
| `backpressure.*` | 三级限额。`max_bytes` 是单实例未消费批次的总字节，`max_global_bytes` 是进程级共享上限 |
| `logging.file` | 可选文件 sink；未配置时只有 stderr。按 16 MiB 轮转、保留 5 份 |
| `features.{id}` | 用户入口覆盖项：`enabled`（启动时自动启用）、`group`/`icon`/`order`（展示覆盖）、`default_config`（与插件默认值合并） |
| `instances[].plugin` | 插件 ID，与 REST 请求体的 `plugin_id` 是同一语义，只是拼写不同 |
| `instances[].id` | 字符串实例 ID，即 REST 路径里的 `{id}`；省略时由宿主生成（见 §5.2） |

- **实例可自动创建**：`instances:` 中的条目在启动时按 `desired_state` 创建；与 feature 启用创建的实例同构、走同一 `instance_create` operation 路径，失败互不影响；
- **示例与文档必须同步**：`illuminator.yaml.example` 与本节保持逐字段一致，字段改动同时更新本节。

### 5.2 实例 ID 与 `stream_id` 的映射

REST 与 WS 用两套标识，必须显式映射，不能靠隐式推断：

| 面 | 标识 | 类型 | 说明 |
|----|------|------|------|
| REST | `id` | string | 用户可见、可读、在进程内唯一；路径与请求体都用它 |
| WS | `instance_id` | u32 | 帧内字段（DICT 条目、`EVENT.instance_id`、`SUBSCRIBE.instance_ids`）；固定宽度，避免每帧带字符串 |
| REST 快照 | `GET /instances` 的 `stream_id` | u32 | 宿主把映射暴露在实例条目上，前端据此把两条通道对上；DICT 条目的 `instance_id` 即此值 |

分配规则：

1. `instances:` 或 `POST /instances` 显式给出纯十进制且落在 `1..2^32-1` 的 `id` 时，`stream_id` 取该数值（便于人读日志）；
2. 其余情况由宿主从实例 ID 池分配，保证**进程生命周期内不复用**（实例删除后其 `stream_id` 不复发给新实例，避免前端把旧 series 绑到新实例）；
3. `0` 保留给「全局事件」，不作为任何实例的 `stream_id`；
4. 前端订阅前必须先从 `GET /instances` 拿到 `stream_id`；DICT 条目的 `instance_id` 与之相同。前端不再从字符串 id 猜测数值。

实现：`stream_id` 由 `Runtime::allocate` 分配——纯十进制 `id` 且落在 `1..2^32-1`、未被占用时直接取该值，否则从实例 ID 池单调分配；两者都在 `used_streams` 里去重，进程内不复用。`GET /instances` 暴露该字段，DICT 条目携带同名值。

## 6. 插件目录扫描与清单

### 6.1 扫描

- 目录来源：`plugin_dirs`（默认 `./plugins:/usr/lib/illuminator/plugins`）；
- 首次扫描在启动时同步执行（只 `stat` + 读文件名，不 `dlopen`），随后逐个 `probe`（取描述符后立即 `dlclose`，失败也发布原因）；
- 增量扫描：`inotify`（`IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE`），**500 ms 去抖**后触发一次 rescan；由 management 循环 `Scanner::poll()` 驱动，容器不支持 inotify 时只告警并保留启动扫描；
- 只处理 `*.so`（可配 `plugin_glob`），符号链接按 `realpath` 去重，避免同一库被加载两次；
- 单目录条目上限 1 000，超出只扫描前 1 000 个并告警。

### 6.2 清单来源：以 `.so` 内嵌描述符为唯一真相

- 描述符来自 `il_plugin_entry()`，包括 `id`、`version`、`abi_major`、`kind`、`capabilities`、三个 schema；
- **可选**旁挂 `foo.plugin.json` 只提供展示信息（`display_name` 覆盖、图标、排序权重、分组），**不参与**加载判定；文件缺失不影响加载，文件非法只告警；
- 不允许「manifest 声明 A、二进制实际是 B」的情况：所有身份信息只信二进制。

### 6.3 四态与索引

索引键：`(plugin_id, abi_major, version)`。同 id 多版本可共存，实例创建时绑定具体版本。

| 状态 | 判定 | 前端展示 |
|------|------|----------|
| **可用**（`available`） | 磁盘上有 `.so`，未加载，校验通过 | 可「加载」 |
| **已加载**（`loaded`） | 已进 Catalog（含 0 个实例） | 显示实例数、可创建实例 |
| **不兼容**（`incompatible`） | 校验失败：`abi_major` 不符、`struct_size` 太小、schema 非法、必需函数为空 | 灰显 + 原因（`abi_major_mismatch: plugin=2 host=1`） |
| **失败**（`failed`） | 校验通过但 `dlopen`/`create`/`configure`/`start` 失败 | 红显 + `load_error` + 「重试」 |

`Incompatible` 与 `Failed` 都必须出现在 `GET /plugins` 中——旧实现直接 `dlclose` 导致前端「插件消失且无解释」，这是要明确修掉的缺陷。

### 6.4 目录变更与运行中实例

- 删除 `.so`：已加载实例继续运行（映射仍在），Catalog 标记 `file_missing`；下次卸载时按 `unload_policy` 处理；
- 覆盖同名 `.so`（同 version）：视为「升级请求」，不自动热替换；只标记 `update_available=true`，由用户显式 `POST /plugins/{id}:unload` 再 `load`；
- 新增更高 `version`：作为独立条目出现，不替换现有实例。

## 7. WS 服务端实现要点

- 握手路径固定 `/api/v1/stream`，拒绝子协议协商以外的扩展；
- 每连接对象持有：有界发送队列 `Outbox`、`seq` 计数器、订阅集合（instance ids + metrics + cadence + since）、`last_pong_ns`、跨线程 inbox；
- 发送路径：数据面把编码后的帧推入每个匹配订阅的连接队列（编码一次，多连接共享 `shared_ptr<const Payload>`）；队列满按 [03 §7.2](03-data-model.md) 的规则淘汰；
- WS 每连接一个 asio strand + 单在途 `async_write`；控制帧队列满则关闭连接（1008），不阻塞数据路径；
- 心跳：每 5 s 发 PING，`15 s` 未回 PONG 关闭连接；
- 关闭码：正常 `1000`，服务端关闭 `1001`，策略违规（持续溢出）`1008`，协议错误 `1002`。

## 8. 未覆盖与待验证

- **V1（待验证）**：Beast 1.90.0 + gcc 9.4 的编译成本与二进制体积。
- **V9（部分验证）**：`server_threads=2` 时 HTTP 与 WS 在同一 `io_context` 上的尾延迟；已过 50 WS + 100 实例短压测，1 kHz 与长时间尾延迟未测。若不满足，提升到 4 线程或拆分为两个 `io_context`（接口已预留）。
- 未覆盖：鉴权与多用户（一期假设本机可信环境，监听默认 `127.0.0.1`）。
- 未覆盖：`/metrics` 的跨实例聚合查询语法（一期按 instance 分组返回）。

## 实现状态（2026-11-28）

> 当前代码基线为 `src/control`、`src/runtime` 与 `src/server`。宿主配置见 `illuminator.yaml.example` 和 `src/runtime/config.cc`。运行时配置目前保存在内存中。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §1 传输栈 | Beast HTTP/1.1 + WS；单 `io_context` + `server_threads`；每连接 strand + 单 `async_write`；请求体/头部限额、15 s 超时 | `src/server/server.{h,cc}`、`src/server/http_session.cc`、`src/server/ws/session.cc` |
| §2.1 健康与元信息 | `/health`、`/plugins`、`/plugins/{id}`、`:load`、`:unload` | `src/server/router.cc` |
| §2.2 功能 | `/features` 列表/单项、`:enable`、`:disable?purge`、`PATCH`；`availability`、`active_operation`、`summary`、`revision` | `src/server/router.cc`、`src/runtime/runtime.cc`、`src/control/features.cc` |
| §2.3 实例 | `/instances` 列表/创建、`/{id}` 查询/`PATCH`/`DELETE`；`priority` 校验；`X-Instance-Id` | `src/server/router.cc` |
| §2.4 操作与查询 | `/operations`、`/operations/{id}`、`/metrics`、`/catalog/series`、`/config`、`/shutdown` | `src/server/router.cc`、`src/runtime/runtime.cc` |
| §2.5/2.6 响应与错误码 | `application/problem+json`；400/404/409/412/413/422/429/503 均有测试覆盖 | `src/server/problem.{h,cc}`、`src/server/control_test.cc` |
| §3 Operation | 环形 200 条、`pending/running/succeeded/failed/cancelled`、per-target 串行、超时转失败、`active()` 查询 | `src/control/commands.{h,cc}` |
| §4.1 幂等 | `Idempotency-Key` + 指纹；重放返回 `200` + `Idempotent-Replayed: true`；同 key 异体 409；记录上限 200 → 429 | `src/control/commands.cc` |
| §4.2 双版本 | 实例 `applied_revision`；feature revision 复用；PATCH 入口与执行前各校验一次 | `src/server/router.cc`、`src/runtime/runtime.cc` |
| §4.3 冲突 | 缺 revision/If-Match → 409；body 与 `If-Match` 不一致 → 400；不匹配 → 412 + 当前快照 + 顶层 config diff；`If-Match: *` 需 `?force=1` | `src/server/router.cc` |
| §5 三处一致 | REST 入口用宿主 JSON Schema 子集校验（`422 schema_validation_failed` + `errors[]`）；插件 `configure(dry_run)` 二次校验；前端 zod 用同一组 fixture | `src/plugin/schema.h`、`src/plugin/config_validator.cc`、`src/plugins/cpu_proc/config.schema.json` |
| §5.1 配置 | YAML → `HostConfig`，字段校验带路径，配置错退出码 2；示例与本节逐字段一致 | `src/runtime/config.{h,cc}`、`illuminator.yaml.example` |
| §5.2 实例映射 | `stream_id` 由运行时分配，REST 快照暴露，DICT 条目携带 `instance_id` | `src/runtime/runtime.cc`、`src/server/ws/frames.cc:68-100` |
| §6.1 扫描 | 启动同步扫描 + `probe`；inotify 增量 + 500 ms 去抖；`plugin_glob`；1000 条上限；不支持 inotify 时告警 | `src/runtime/scanner.{h,cc}` |
| §6.3 四态 | `available/loaded/incompatible/failed` + 原因与 `file_missing` | `src/plugin/catalog_iface.h`、`src/runtime/runtime.cc` |
| §7 WS 服务端 | 握手、订阅、heartbeat、关闭码、有界队列、RESYNC、全量 DICT 重推 | `src/server/ws/{session,hub,frames}.cc` |

### 未实现 / 未覆盖

| 条目 | 归属 | 说明 |
|------|------|------|
| §5.1 `--persist` 原子写回 | 本轮不做 | 传 `--persist` 打印提示并返回 2；运行期状态只在内存 |
| 完整 JSON Schema 2020-12 | 子集实现 | 只覆盖 cpu_proc 所需关键字（type/object/properties/required/additionalProperties/min/max/length/enum/default 等）；未知关键约束拒绝 |
| §4.3 完整 JSON diff | 未做 | 412 只回当前快照与 `{current, submitted}` 顶层 config，前端提供「重新加载 / 强制覆盖」 |
| 鉴权与多用户 | 一期假设本机可信 | 监听默认 `127.0.0.1`，无认证 |
| 跨实例聚合查询语法 | 一期不做 | `/metrics` 按 instance 分组返回 |
| **V9（HTTP/WS 尾延迟）** | 已短压测 | 50 WS + 100 实例短压测通过；未做 1 kHz 与长时间尾延迟测量 |

补充验收由 `//src/control:commands_test` 与 `//src/server:runtime_integration_test` 覆盖，包含同名独立实例、跨入口配置修改、停用与重新启用、幂等、过期及资源占用。

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| feature 状态机 | 设计为持久化状态字段 | `enabling`/`disabling` 由在途 operation 推导，不落盘；`failed` 依据 feature_errors 与实例实际状态推导 | 文档已改（§2.2） |
| `permission_required` 的 HTTP 码 | 设计稿未定 | 统一 409（不是 403/422） | 已收敛到 §2.2/§2.6 |
| `GET /metrics` 的 `exclude_labels` | 最终方案写服务端同步支持 | 仅前端 panel 层过滤 | 03 §8 已按实现记录；是否补服务端参数待裁决 |
| 校验器能力 | §5 原写 JSON Schema 2020-12 | 子集校验器 + 手写 metric schema 解析 | 文档已按实现记录；二期换完整实现 |
