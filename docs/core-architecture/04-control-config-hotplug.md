# 04 PluginManager、动态配置与热插拔

[返回总览](../core-architecture-redesign.md)。外部控制统一进入 PluginManager，插件数据仍通过 Pipeline 和 AsyncChannel 流动。

> 实施状态：`RuntimeConfig`/严格 YAML、`ApplyConfig`、版本冲突、
> `Pause/Resume/Reconfigure/RemoveInstance`、动态 Sink 删除与 CLI
> `run --config` 已实现；HTTP/JSON Patch/远程操作状态不在本期，见
> [实施状态](../implementation-status.md)。

## 1. 配置沿用 ConfigValue / GlobalConfig / EngineConfig

YAML、CLI 和 HTTP JSON 都先转换为同一种完整配置，再校验和应用。保留现有名字和结构方向：

- GlobalConfig：全局参数，以及新增的插件和 Pipeline 配置列表。
- EngineConfig：线程池、通道和资源预算，增加 process_pool_threads 等参数。
- ConfigValue：每个插件自己的嵌套配置，保留布尔、整数、数组、对象等类型。

插件/Pipeline 的配置项可以用 PluginConfig / PipelineConfig 等直接的数据结构名描述。这些是 GlobalConfig 中的数据，不是新增运行组件。

下面是当前已支持的格式（完整示例见
[`illuminator.yaml.example`](../../illuminator.yaml.example)）：

```yaml
api_version: 1
global:
  data_dir: ./data
  plugin_dirs: []
engine:
  collect_pool_threads: 2
  process_pool_threads: 2
  sink_pool_threads: 2
  max_plugin_instances: 256
  managed_memory_bytes: 67108864
  channel:
    size: medium
    drop_policy: drop_newest
plugins:
  - id: cpu
    type: system_cpu
    config_revision: 1         # 可选，用于陈旧更新检测
    desired_state: running     # running | stopped | paused
    run_mode: shared
    config:
      interval_ms: 1000
      per_cpu: true
  - id: record
    type: recording
    config:
      output_dir: ./data
      feature_name: cpu
      auto_start: true
pipelines:
  - name: cpu_monitor
    source: cpu
    sinks: [record]
```

保留 source / processors / aggregator / sinks 的 Pipeline 表达。`plugins`
是列表，`id` 唯一；一个实例只能在一个 Pipeline/角色中使用。当前不支持
`SinkBindingSpec` 的 delivery/channel 覆盖，也不支持命名连接图。

`run_mode` 取 `shared`（默认）或 `dedicated`；`process` 明确拒绝。
当前 `dedicated` 虽可解析，但 `ApplyConfig` 返回 `kUnimplemented`，实现进度见
[实施状态](../implementation-status.md)。

PluginManager 检查实例 ID、配置类型、Pipeline 引用、数据类型、共享实例限制和资源额度。线程数等全局配置可能要求重启宿主，不能统一承诺在线生效。

best_effort 允许明确的丢失；可靠录制需要另外实现磁盘配额、WAL/确认等协议，不是修改一个配置字符串就能得到无损保证。

## 2. PluginRegistry 提供配置说明

每种插件在 PluginRegistry 注册以下说明，创建实例前就可查询：

| 信息 | 用途 |
| --- | --- |
| 名字、版本、PluginType、稳定等级 | 类型发现和兼容判断 |
| 配置 schema、版本、默认值、界面提示 | 校验和前端表单 |
| 输入输出数据 schema、版本范围 | Pipeline 连接检查 |
| 平台与能力要求 | 注册时说明支持范围，运行时 CheckSupport 复核 |
| 支持的更新方式、动作和查询 | 前端知道哪些操作可用 |
| 内存、在途任务、文件/探针、独占资源限制 | 创建与更新前准入 |

schema 采用 JSON Schema 2020-12 的选定子集，支持嵌套对象、数组、枚举、显式类型分支等。类型说明不是固定几个 interval/pid 开关，也不把参数全部转成字符串。

例如 on-CPU profiler 可以声明：

```json
{
  "$id": "illuminator://schema/oncpu_profile/config/1",
  "type": "object",
  "additionalProperties": false,
  "required": ["sample_hz", "target"],
  "properties": {
    "sample_hz": {
      "type": "integer", "minimum": 1, "maximum": 999,
      "x-update-hint": "pause_and_update"
    },
    "target": {
      "oneOf": [
        {
          "type": "object", "additionalProperties": false,
          "required": ["kind", "pids"],
          "properties": {
            "kind": {"const": "pids"},
            "pids": {
              "type": "array", "minItems": 1, "uniqueItems": true,
              "items": {"type": "integer", "minimum": 1}
            }
          }
        },
        {
          "type": "object", "additionalProperties": false,
          "required": ["kind", "path"],
          "properties": {
            "kind": {"const": "cgroup"},
            "path": {"type": "string", "minLength": 1}
          }
        }
      ]
    }
  }
}
```

999Hz 只表示示例字段上界，不是安全负载承诺。实际权限、cgroup 能力、Map 容量、采样率与栈深组合等，仍由插件检查并通过 ResourceLimiter 准入。

使用维护中的 schema validator，并验证目标平台可构建（当前先验证 Linux）；不支持的关键字在注册类型时拒绝，不能静默忽略。未知配置字段默认报错，避免拼写错误被当成更新成功。

x-update-hint 和表单提示只影响显示，实际步骤由插件 PlanUpdate 和当前能力决定。同一参数在不同内核/设备上可能需要在线修改、暂停或重建。

## 3. 灵活更新：完整配置、Patch 和动作

PluginManager 接受完整目标配置，也支持 RFC 6902 JSON Patch。Patch 先生成完整的新 ConfigValue，再走同一套校验。首期不增加多种 null/数组语义不同的 Patch 方言。

```json
[
  {"op": "test", "path": "/config/sample_hz", "value": 49},
  {"op": "replace", "path": "/config/sample_hz", "value": 99},
  {"op": "replace", "path": "/config/target", "value": {"kind": "pids", "pids": [123, 456]}}
]
```

过滤表达式、聚合窗口/容量、录制目录/轮转规则都通过相同配置机制，不为每个字段增加一个管理器方法。

rotate、snapshot、reset 等一次性动作另外注册输入/输出 schema、权限、超时和幂等规则。它们不是可回滚配置；例如清空计数不能假装可以自动恢复。插件不开放任意反射调用或浏览器指定的动态库路径。

## 4. PluginManager 记录意图与实际结果

每个实例保存并公开：

```text
实例 ID、类型、instance_version
期望状态 desired_state、期望配置 desired_config、desired_revision
实际状态 actual_state、生效配置 applied_config、applied_revision
所在 Pipeline、pipeline_version
health、实际资源、last_operation_id、last_error、数据缺口
```

instance_version 表示同一 ID 下第几次创建的对象，用于识别替换前的旧任务；pipeline_version 表示连接版本，不新增独立版本管理组件。

整个配置有单调递增的 config_revision，用于并发修改检查。未变化插件保持自己的生效版本；旧 batch 不因其他插件更新而被重标。

提交成功表示请求已接受，不表示 Reconfigure 已完成。PluginManager 先记录期望，再推进操作，成功后更新生效配置。失败时保留真实状态，不显示一个脱离实际资源的“已回滚”。

首期由 PluginManager 的管理任务串行推进配置操作，数据线程池继续工作。客户端用 ETag / If-Match 防止覆盖他人的修改，旧版本请求返回 412。

## 5. 启停、暂停和删除的区别

```mermaid
stateDiagram-v2
    [*] --> Created
    Created --> Initialized: Init 成功
    Initialized --> Starting: Start
    Starting --> Running: 资源就绪并开放输入
    Running --> Pausing: Pause
    Pausing --> Paused: 旧调用结束
    Paused --> Running: Resume
    Running --> Stopping: StopPlugin
    Paused --> Stopping: StopPlugin
    Stopping --> Stopped: 排空并 Stop 成功
    Stopped --> [*]: 解除引用后删除
    Starting --> Failed: 启动失败
    Running --> Failed: 业务故障
    Failed --> Stopping: 清理已有资源
    Stopping --> Isolated: 不可取消调用超时
```

生命周期状态与第 02 篇的 Idle/Ready/Running/Waiting 调度状态是两组独立字段。一个生命周期正常运行的插件，没有输入时调度状态仍是 Idle。

| 操作 | 行为 |
| --- | --- |
| 创建但禁用 | 校验并保存配置，可不创建运行对象 |
| 启用/启动 | 创建新实例，CheckSupport / Init / Start，按下游到上游顺序开放数据 |
| 暂停 | 停止采集与新工作，保留可恢复资源；BPF 关闭 gate，仍可能持有 Map/Link |
| 恢复 | 复核能力与额度后恢复；记录暂停区间，差值指标重新建立基线 |
| 停用 | 停新输入、排空、等待任务、Flush、Stop；保留配置 |
| 删除 | 完成停用并解除引用，再删除配置和对象 |
| 替换 | 同一 ID 创建新 instance_version，安全退掉旧对象；可能存在采样间隙 |

删除仍被 Pipeline 引用的插件时拒绝，或要求同一更新中移除/修改对应连接。暂停必要 Sink 时也要暂停相关上游或切换连接，不能让数据永久堵住。

Failed 不表示没有资源；Isolated 表示仍有不可终止的调用，需要保留它会访问的对象和句柄。重新启用使用新对象，不复用已经完成 Stop 的生命周期。

## 6. 更新计划沿用 Reconfigure 的语义

| 更新方式 | 例子 | PluginManager 怎么做 |
| --- | --- | --- |
| online | 不改变旧批次含义的后续轮转阈值 | 等该实例当前方法结束，在串行点 Reconfigure |
| pause_and_update | 聚合窗口、内核过滤表、部分采样率 | 暂停输入、等待旧数据、输出旧窗口，再 Reconfigure 和 Resume |
| restart_plugin | 探针类型、无法原地更换的输出资源 | 准备或重建新 Plugin，更新连接，安全停止旧实例 |
| restart_host | 线程池大小、无法迁移的平台后端 | 返回需要宿主重启，首期不伪装为热更新 |
| unsupported | 目标平台缺能力或配置非法 | 拒绝，保持旧状态 |

在线更新也不能并发进入正在 Collect/Write 的同一实例。后台独立快照任务可以继续保留旧配置版本，但不允许按新配置重新解释旧结果。聚合窗口缩短必须明确旧窗口 Flush、迁移或丢弃策略。

PluginUpdatePlan 记录基准配置版本、目标摘要、受影响插件/Pipeline、资源峰值、独占资源、状态处理、可能间隙、恢复办法和有效期。准备新旧资源并存时计入双份峰值，预算不够可以拒绝或明确先停旧再准备。

## 7. 一次配置更新的完整流程

```mermaid
sequenceDiagram
    participant Client as 前端或 CLI
    participant Manager as PluginManager
    participant Plugin as 受影响插件
    participant Pipeline as Pipeline
    Client->>Manager: 提交目标配置、版本条件、请求 ID
    Manager->>Manager: 校验、生成计划、预留额度
    Manager-->>Client: 已接受 + operation_id
    Manager->>Plugin: 准备新配置所需资源
    Plugin-->>Manager: 准备结果
    Manager->>Pipeline: 暂停受影响入口、等待旧数据和任务
    Pipeline-->>Manager: 等待完成或超时
    Manager->>Plugin: Reconfigure 或启动新实例
    Plugin-->>Manager: 实际执行结果
    Manager->>Pipeline: 更新连接并恢复输入
    Manager->>Manager: 记录生效配置和操作结果
    Manager->>Plugin: 清理不再使用的旧资源
    Client->>Manager: 查询操作或订阅状态
    Manager-->>Client: 实际配置、状态、错误和间隙
```

1. 校验：检查 schema、真实能力、Pipeline 类型/无环约束、权限和预计资源。
2. 准备：预留队列/内存/探针额度，预打开文件或构造新 Map；尚不开放新采样。
3. 暂停与等待：先等采集任务完成，再确定旧数据范围，等待相关转换、聚合和输出结束。
4. 应用：互斥调用 Reconfigure，或启动新对象；外部设备、attach、连接建立仍可能失败。
5. 记录与恢复：发布有效配置/连接版本，恢复允许的输入，batch 使用真实版本。
6. 清理：等旧任务、回调与数据引用都结束，再关闭旧资源；清理进度仍属于该操作。

只有内存配置切换可以设计成简单不可失败的动作，跨内核、文件系统和远端服务不存在通用 ACID 事务。首期优先短暂停顿后的安全更新，不以未验证的状态迁移追求“零停顿”。

| 失败位置 | 结果 |
| --- | --- |
| 校验/额度检查 | 拒绝，不改变旧行为 |
| 准备新资源 | 释放新资源，旧实例继续运行 |
| 等待旧任务超时 | 能恢复则重开旧输入并报告间隙；不能取消则隔离 |
| Reconfigure/新实例启动失败 | 按计划恢复旧配置和资源；恢复失败标为实际失败，不能报告完整回滚 |
| 新配置有效但旧资源清理失败 | AppliedWithCleanupError，保留旧资源额度并有界重试 |
| 部分外部动作不可逆 | FailedPartial，返回各实例实际状态和受影响时间段 |

操作阶段名只是查询字段，不增加对应的公开类。管理器可以按校验、准备、应用、清理等职责拆私有实现文件。

### 配置持久化与崩溃恢复

PluginManager 用有界日志记录操作、前后配置版本和完成阶段，配置文件原子替换并按要求同步。内存连接切换和磁盘写入不是天然原子操作，重启后根据最后提交配置和日志重新创建实例；未完成操作标为 Interrupted 或需要重新检查。

没有 WAL 的内存 batch 不能恢复；未采集区间记录为缺口。远端已收到但本地没记确认的数据，重试可能重复。

控制服务作为配置唯一写入口；启动文件用于导入/初始配置。手工文件 reload 同样提交给 PluginManager，携带版本并走更新流程，不形成另一条无版本覆盖路径。

## 8. PluginManager 是前端和 CLI 的共同入口

面向调用方提供 ListPlugins、GetPluginInfo、CreatePlugin、StartPlugin、PausePlugin、ResumePlugin、ReconfigurePlugin、StopPlugin、RemovePlugin、PlanUpdate、GetOperation 等直接方法。这里大部分是拟新增接口，当前 PluginManager 仍主要负责发现与加载。

历史查询转交 StorageBackend，实时订阅使用 Pipeline 的输出分支和后续 StreamSink。PluginManager 统一处理权限、实例 ID、预算和订阅登记，不自己实现数据库或网络发送循环。

HTTP 适配器负责协议转换，不能拿 Plugin 裸指针绕过管理器。以下是未来协议：

| 接口 | 作用 |
| --- | --- |
| GET /api/v1/plugin-types | PluginRegistry 中的类型、能力与配置说明 |
| GET /api/v1/schemas/{schema_id} | 配置、数据、动作 schema；路径参数需编码 |
| GET /api/v1/plugins | 插件实例与期望/实际状态 |
| GET /api/v1/plugins/{id} | 配置版本、资源、错误、可用操作 |
| GET /api/v1/pipelines | Pipeline 组合、连接和版本 |
| GET /api/v1/budget | InfrastructureManager / ResourceLimiter 的资源情况 |
| POST /api/v1/update-plans | 可选更新预览 |
| POST /api/v1/operations | 提交启停、修改、删除等操作，返回操作 ID |
| GET /api/v1/operations/{id} | 查询阶段、结果、间隙和清理状态 |
| POST /api/v1/operations/{id}:cancel | 尽力取消；已经不可逆的阶段返回冲突 |
| POST /api/v1/plugins/{id}/actions/{action} | 注册的类型化动作 |
| GET /api/v1/data | 有限范围/返回量的实时或历史查询 |
| GET /api/v1/events | SSE 状态通知 |
| GET /api/v1/stream | WebSocket 数据订阅 |

更新预览可选，不是每次操作都要人工二次确认。客户端可以直接提交，管理器在内部完成全部步骤；预览计划有有效期、配置摘要和基准版本，应用时仍需复核资源。

```http
POST /api/v1/operations
If-Match: "config-17"
Idempotency-Key: 7a88f6bd-client-request
Content-Type: application/json
```

```json
{
  "kind": "reconfigure_plugin",
  "plugin_id": "cpu",
  "patch": [{"op": "replace", "path": "/config/interval_ms", "value": 500}]
}
```

```json
{
  "operation_id": "op-42",
  "phase": "accepted",
  "base_revision": 17,
  "status_url": "/api/v1/operations/op-42"
}
```

请求 ID 在明确保留期内去重，相同 ID 不同内容返回冲突。操作结果包含 desired_revision、applied_revision、actual_state、errors、gaps，不只返回 ok:true。

建议固定错误码：格式/schema 400/422（协议中统一选择）、认证/权限 401/403、不存在 404、状态/资源冲突 409、版本失败 412、请求过量 429、暂不可用 503。错误体带稳定 code、字段路径、插件 ID 和能否重试。

## 9. 查询与订阅的数据约定

轻量查询读取已发布快照；需要读取可变插件状态的查询进入该插件队列。长历史查询使用独立并发和时间范围额度，不在 ProcessPool 中全表扫描。

数据订阅可支持 plugin_ids、输出名、schema、字段选择、时间范围、降采样、max_hz、max_bytes 的受支持子集。状态事件与数据各自有序号；重连游标只在有界保留窗口内有效，过期返回 reset/gap，要求重新读取快照。

```json
{
  "event_seq": 108,
  "kind": "plugin.changed",
  "plugin_id": "cpu",
  "instance_version": 3,
  "desired_revision": 18,
  "applied_revision": 18,
  "actual_state": "running",
  "operation_id": "op-42"
}
```

数据帧包含 protocol_version、schema/version、stream_id、plugin_id、instance_version、配置版本、pipeline_version、sequence、time_range、payload。首期可以 JSON batch，未来协商二进制编码；内部仍传 DataBatch，不逐事件 JSON 序列化。

慢客户端使用独立有界队列，允许降采样、报告丢失或断开，不阻塞采集和必要录制。订阅、查询与控制均做权限检查。

未来页面自动启用轻量采集时，记录请求方与有效期，并与 CLI/其他用户的显式启用请求合并；关闭页面不能误停其他人的采集。昂贵 profiling 单独控制和准入，核心仍只有一个 PluginManager 管理入口。

## 10. 对外服务的生产要求

网络宿主默认本地绑定，远程部署按实际接入方式提供鉴权、授权、TLS/可信代理、审计与限流。BPF 操作属于受限能力，不允许浏览器上传任意探针或读取任意文件路径。

凭据使用引用并脱敏返回；表单提示不能替代服务端校验。限制文档大小、嵌套深度、数组长度、表达式执行成本和并发操作。

连接断开不自动取消已接受操作；客户端可以重新查询或显式申请取消。结果按有限保留周期保存，取消遵守不可逆阶段限制。
