# 04 配置、控制与可视化接入

[架构总览](../core-architecture-redesign.md)。实际配置见仓库根目录 `illuminator.yaml.example`。

## API 4 配置

```yaml
api_version: 4
global:
  log_level: info
  data_dir: ./data
  pipeline_dirs: []
engine:
  process_pool_threads: 2
  sink_pool_threads: 2
  event_loop_threads: 1
  management_threads: 1
  max_pipeline_instances: 64
  process_max_queue_items: 128
  sink_max_queue_items: 128
  process_max_in_flight: 64
  sink_max_in_flight: 64
  channel:
    size: medium
    drop_policy: drop_newest
    backpressure_high: 0.8
    backpressure_low: 0.2
pipelines:
  - id: cpu
    type: system_cpu
    desired_state: running
    config_revision: 1
    config: {interval_ms: 1000, per_cpu: true}
    outputs:
      - id: file
        type: recording
        config: {feature_name: cpu, output_dir: ./data, auto_start: true}
```

id 在 Pipeline 之间唯一，输出 id 在所属 Pipeline 内唯一；不同 Pipeline 不能共享可变业务实例或输出对象。每个 Pipeline 至少一个输出。`desired_state` 可为 running、paused、stopped；没有 run_mode、dedicated 或按节点指定线程池的配置。

宿主层字段严格校验。Pipeline config 是扁平 ConfigValue，嵌套使用点号、列表使用 `_size` 和数字索引。Pipeline 和输出各自校验业务字段。根配置 API 1/2/3、modules/plugins/steps、collect_pool_threads 等旧字段会报错，不能静默忽略。

ProcessPool 和 SinkPool 线程数 0 表示默认 2；事件和管理线程数当前只接受 1。各池 queue/in_flight 0 表示不限制。`managed_memory_bytes` 目前仅保存为预留配置，**尚未实施全局内存准入**。

`global.data_dir` 用作 CLI 单 Pipeline 运行的默认目录；显式配置的输出必须在自身 `config.output_dir` 中指定目录，不会自动继承 global.data_dir。

## 管理接口

| 接口 | 语义 |
| --- | --- |
| `ApplyConfig(RuntimeConfig)` | 同步、仅全局停止后，先构造验证全部新实例，再替换旧配置 |
| `Start()` / `Stop()` | 同步启动/停止宿主托管 Pipeline；停止失败保留池与资源 |
| `StartPipeline(id)` / `StopPipeline(id)` | 宿主运行期间异步启停一个完整 Pipeline |
| `Pause(id)` / `Resume(id)` | 异步暂停/恢复 Pipeline 的整条业务工作流 |
| `Reconfigure(id, config, expected_revision)` | 异步校验版本、暂停、Flush、更新、按原状态恢复 |
| `RemovePipeline(id)` | 异步停止排空后移除完整 Pipeline，其他 Pipeline 继续运行 |
| `GetOperation(op_id)` | 查询 pending/running/succeeded/failed 和 Status、applied revision |
| `GetSnapshot(id)` | 复制 Pipeline 描述、期望/实际状态、配置版本、会话、队列/压力/错误等快照 |

上述类在 `src/pipelines/infra/pipeline_manager.h`。异步接口返回 operation id 不等于执行成功，客户端应查询终态。错误码区分 not found、conflict、resource exhausted、requires restart 等情况。

只有一个管理线程推进变更。接收请求时和实际执行时都校验 expected_revision，避免排队期间其他操作已更新配置。配置已成功应用但 Resume 失败时，applied revision 仍需递增，运行状态和错误另外上报。

操作过程在资源调用前取快照副本，释放全局锁，再等待 Pipeline 或执行资源操作。快照查询不会被慢 Reconfigure/Stop 长时间挡住。资源路径等 ResourceInfo 在静默点采集后缓存，查询不直接进入业务对象；目前全局 Stop 后刷新完整输出资源信息。

全量替换配置必须 Stop 后 ApplyConfig；尚不支持运行期任意新增/重连拓扑。Pipeline 内部步骤与输出不作为独立管理实例。内部 PipelineExecutor 的输出连接移除能力是宿主设施，不等于前端可以单独管理业务 helper。

## 会话与前后端

每次 Pipeline Start 创建进程内单调递增 session id，Pause/Resume 不换会话。快照包含 started_ns、stopped_ns、completion，以及批次数、记录数、触发遗漏、输入/输出丢弃和错误。数据元信息包含 pipeline_id 与 session_id，便于关联录制。

这些结构足够支撑后续控制面：Pipeline 列表和健康卡片、会话状态、暂停/恢复按钮、配置版本冲突提示、操作进度以及队列压力。前端的数据查询应使用独立的读取/分析服务，不能直接调用 Pipeline 采集方法。

本期未实现 HTTP/WebSocket、鉴权、配置 JSON Schema、持久化操作审计或 UI。可视化应展示完整 Pipeline 和诊断阶段，不能把 `phase` 误当作可任意拖拽重连的通用处理图。高吞吐数据推送还需要专门的慢订阅者和保留策略。
