# 04 · 控制面（REST + WS 服务端）

> 读者：实现 `src/server` 的工程师、调用 REST 的前端与脚本作者。
> 前置：[01-runtime.md](01-runtime.md) 的生命周期状态机、[03-data-model.md](03-data-model.md) 的 WS 帧格式。
> 本文定义资源模型、operation 语义、并发控制、配置校验与目录扫描；HTTP/WS 栈为 Boost.Beast + asio。

## 1. 传输栈

| 项 | 决策 |
|----|------|
| 库 | Boost.Beast（HTTP/WebSocket）+ Boost.Asio，BCR `boost.beast` 1.90.0 |
| io_context | **单例**，HTTP 与 WS 共用；`server.server_threads`（默认 2）个线程跑 `io_context.run()` |
| HTTP 版本 | HTTP/1.1，`Connection: keep-alive`；不做 HTTP/2 |
| WS | RFC 6455，二进制帧；每个连接一个 writer 线程 + 有界发送队列 |
| 写队列 | 自管：每连接 `deque<Frame>`，受 `ws_queue_bytes` / `ws_queue_frames` 双限额约束 |
| 背压来源 | 不依赖 Beast 内部缓冲；`async_write` 完成后才从队列取下一帧 |
| 请求上限 | 请求体 ≤ 1 MiB，头部 ≤ 16 KiB；超限 413 |
| 超时 | 读超时 15 s，写超时 15 s；WS 心跳 5 s |

不采用 `cpp-httplib`（WS 每连接一线程、无背压查询）与 `uWebSockets`（不在 BCR、需要 C++20）。理由见 ADR-002。

**线程归属**：HTTP handler 运行在 server 线程，**不得**直接触碰 Scheduler/Catalog 内部状态；所有变更请求封装为命令投递给 management 线程，handler 只返回 202 + operation id。

**待验证 V1**：Beast 的编译成本（头文件重量、gcc 9.4 下的编译时间与内存）尚未在本仓实测，M0 阶段做 spike。

## 2. REST 资源表

Base：`http://127.0.0.1:8090/api/v1`（`server.listen` 可配）。

### 2.1 健康与元信息

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/health` | — | `200 {status:"ok"\|"degraded"\|"shutting_down", version, uptime_s, instances:{running,paused,failed}, ws_clients}` | — |
| GET | `/plugins` | `?state=` 可选过滤 | `200 {plugins:[{id, version, abi_major, abi_minor, kind, capabilities, state, load_error?, path, mtime}]}` | — |
| GET | `/plugins/{id}` | `?version=` 可选 | `200 {id, version, display_name, kind, capabilities, config_schema, metric_schema, ui_schema, state, instances:[...]}` | 404 `plugin_not_found` |
| POST | `/plugins/{id}:load` | `{version?, path?}` + `Idempotency-Key` | `202` + `Location: /api/v1/operations/{op}` | 404 `plugin_not_found`、409 `operation_in_flight`、422 `incompatible` |
| POST | `/plugins/{id}:unload` | `{version?, force?}` + `Idempotency-Key` | `202` + `Location` | 404、409 `plugin_has_instances`（未 force 时） |

### 2.2 实例

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/instances` | `?plugin=` 可选 | `200 {instances:[{id, plugin_id, version, state, desired_state, applied_revision, desired_revision, priority, band, config, stats:{step_us_ewma, step_overruns, dropped_*, series_count, stalled_count}}]}` | — |
| POST | `/instances` | `{plugin_id, instance_id?, config, desired_state:"running"\|"paused", priority?}` + `Idempotency-Key` | `202` + `Location` + 头 `X-Instance-Id` | 404 `plugin_not_found`、409 `instance_exists`、422 `schema_validation_failed` |
| GET | `/instances/{id}` | — | `200` 同单条结构 | 404 `instance_not_found` |
| PATCH | `/instances/{id}` | `{config?, desired_state?, revision}` + 头 `If-Match: "rev-N"` | `202` + `Location` | 404、409 `revision_conflict`、412 `precondition_failed`、422 |
| DELETE | `/instances/{id}` | — + `Idempotency-Key` | `202` + `Location`（排空后移除） | 404、409 `operation_in_flight` |

### 2.3 操作与查询

| 方法 | 路径 | 请求 | 响应 | 错误码 |
|------|------|------|------|--------|
| GET | `/operations/{id}` | — | `200 {id, kind, target, state, from_rev, to_rev, error?, created_at, started_at?, finished_at?}` | 404 `operation_not_found` |
| GET | `/operations` | `?state=&limit=` | `200 {operations:[...]}`（最近 200 条） | — |
| GET | `/metrics` | `?instance=&metric=&from=&to=&step=&max_points=` | `200 {series:[{series_id, instance, metric, labels, unit, type, points:[{t,min,max,avg,last,count}]}]}` | 400 `invalid_query`、404 `series_not_found` |
| GET | `/catalog/series` | `?instance=&metric=&limit=` | `200 {series:[{instance, series_id, metric, labels, unit, type, first_ts, last_ts, points}]}` | — |
| GET | `/config` | — | `200` 生效中的宿主配置（脱敏） | — |
| POST | `/shutdown` | `{}` | `202` + `Location` | 409 `already_shutting_down` |

### 2.4 统一响应约定

- Content-Type：成功 `application/json`；错误 `application/problem+json`（RFC 7807）；
- 错误体：`{type, title, status, detail, instance?, errors?:[{path, message}], current_revision?}`；
- 时间：全部 ISO-8601 UTC（`2026-11-26T03:20:00Z`），毫秒精度；
- 所有变更类请求的响应头包含 `X-Request-Id`，与日志的 request id 一致。

### 2.5 错误码表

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
| `shutdown` | global | 优雅关闭 |

规则：

- operation 由 management 线程**串行**执行（一次一个），保证 Catalog 变更有序、`dlopen` 不并发；
- 每个 operation 有超时：`plugin_load/unload` 30 s，`instance_*` 10 s，超时转 `failed{timeout}` 并记录已完成步骤；
- operation 记录保留最近 200 条，超出按 FIFO 淘汰（内存有界）；
- 实例状态变更同时写入 operation 与 WS EVENT，两个通道信息一致（同一事件源）。

## 4. 幂等与并发控制

### 4.1 幂等

- 所有 `POST`/`PATCH`/`DELETE` 接受 `Idempotency-Key: <uuid>`；
- 同一 key 在 `server.idempotency_ttl_s`（默认 60 s）内重复提交 → 返回**同一** operation（`200` + 相同 `Location`，响应头 `Idempotent-Replayed: true`），不产生第二个实例；
- 同一 key 但请求体不同 → `409 idempotency_key_reuse`；
- key 只在内存中保存（进程重启后失效），符合「前端重试」的使用场景。

### 4.2 双版本（desired / applied）

| 版本 | 含义 | 递增时机 |
|------|------|----------|
| `desired_revision` | 用户最后一次成功提交的配置版本 | PATCH 校验通过、写入 desired 配置时 |
| `applied_revision` | 插件实例当前实际生效的版本 | `configure(dry_run=0)` 或 `start()` 成功返回后 |

- 两者不等即表示「有变更未应用」，REST 与前端都显示 `pending_revision`；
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
- 同一 target 的 operation 不并发：新请求在 target 已有 pending/running 时返回 409 `operation_in_flight` 并给出已有 operation id（前端可轮询）。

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

源码真相是 `illuminator.yaml`（示例见仓库根 `illuminator.yaml.example`）。运行时变更默认只在内存生效；`--persist` 时原子写回（临时文件 + `rename` + 保留 `.bak`）。

```yaml
listen: 127.0.0.1:8090
plugin_dirs:
  - ./plugins
  - /usr/lib/illuminator/plugins
runtime:
  compute_threads: 2
  blocking_threads: 2
  server_threads: 2
scheduler:
  step_budget_us: 300
  step_budget_bytes: 65536
  step_timeout_ms: 3000
  misfire_policy: fire_once
plugins:
  unload_policy: auto
  unload_grace_ms: 5000
  max_quarantined: 32
data:
  max_series_per_instance: 20000
  max_series_total: 200000
  retention_points: 600
  rollup_windows: [1, 10, 60]
server:
  ws_queue_bytes: 4194304
  ws_queue_frames: 2000
  idempotency_ttl_s: 60
  max_pending_ops: 64
```

## 6. 插件目录扫描与清单

### 6.1 扫描

- 目录来源：`plugin_dirs`（默认 `./plugins:/usr/lib/illuminator/plugins`）；
- 首次扫描在启动时同步执行（只 `stat` + 读文件名，不 `dlopen`），随后**异步**逐个 `load`；
- 增量扫描：Reactor 上的 inotify（`IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE`），**500 ms 去抖**后触发一次 rescan；
- 只处理 `*.so`（可配 `plugin_glob`），符号链接按 `realpath` 去重，避免同一库被加载两次；
- 单目录条目上限 1 000，超出只扫描前 1 000 个并告警。

### 6.2 清单来源：以 `.so` 内嵌描述符为唯一真相

- 描述符来自 `il_plugin_entry()`，包括 `id`、`version`、`abi_major`、`kind`、`capabilities`、三个 schema；
- **可选**旁挂 `foo.plugin.json` 只提供展示信息（`display_name` 覆盖、图标、排序权重、分组），**不参与**加载判定；文件缺失不影响加载，文件非法只告警；
- 不允许「manifest 声明 A、二进制实际是 B」的情况：所有身份信息只信二进制。

### 6.3 三态与索引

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
- 每连接对象持有：`bounded_queue<Frame>`、`seq` 计数器、订阅集合（instance ids + metrics + cadence）、`last_write_ns`；
- 发送路径：数据面把编码后的帧 `push` 到每个匹配订阅的连接队列（编码一次，多连接共享 `shared_ptr<const Frame>`）；队列满按 [03 §7.2](03-data-model.md) 的规则淘汰；
- 心跳：每 5 s 发 PING，`15 s` 未回 PONG 关闭连接；
- 关闭码：正常 `1000`，服务端关闭 `1001`，策略违规（持续溢出）`1008`，协议错误 `1002`。

## 8. 未覆盖与待验证

- **V1（待验证）**：Beast 1.90.0 + gcc 9.4 的编译成本与二进制体积。
- **V9（待验证）**：`server_threads=2` 时 HTTP 与 WS 在同一 `io_context` 上的尾延迟表现，需要 M4 用 50 个 WS 连接 + 1 kHz 数据实测；若不满足，提升到 4 线程或拆分为两个 `io_context`（接口已预留）。
- 未覆盖：鉴权与多用户（一期假设本机可信环境，监听默认 `127.0.0.1`）。
- 未覆盖：`/metrics` 的跨实例聚合查询语法（一期按 instance 分组返回）。
