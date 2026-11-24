# Illuminator

Illuminator 是可嵌入的 C++17 性能采集运行时，目前支持 Linux `/proc` 指标和指定进程的 eBPF On-CPU 分析。

**每个具体业务继承 Pipeline，在子类中按顺序完成采集、处理与聚合，最终输出异步写出。** 内部采集器和处理器是普通 C++ 组件，无需实现统一 Plugin 接口。不同 Pipeline 共享线程池并发运行。

```text
EventLoop（定时 / fd） → Pipeline 内部执行器的有界 FIFO
                              ↓
                  ProcessPool：完整业务工作流
                  采集 → 处理 → 业务聚合（普通调用）
                              ↓
                      每输出连接的有界 FIFO
                              ↓
                   SinkPool：Write / Flush / 关闭
```

默认一个事件线程、一个管理线程、两个 ProcessPool worker、两个 SinkPool worker。没有 CollectPool、专属 ProcessThread 或公开 TimerWheel。工作流可以保存业务进度协作续跑；预算不能抢占正在执行的长调用。

## 构建与测试

要求 Linux、Bazel 7、C++17 编译器和 Python 3。全量构建/测试需要 libsqlite3-dev、libbpf-dev、libelf-dev、zlib1g-dev；启用 eBPF 探针另需 clang 和 bpftool。默认 CLI 不加载 eBPF。

```bash
bazel build //src/...
bazel test //src/... --test_output=errors
bazel test //src/... --config=asan
bazel test //src/... --config=tsan
bazel test //src/... --config=ebpf
```

## 快速运行

```bash
# 无特权合成业务，验证调度与录制
bazel run //src/cli:illuminator -- demo --duration 2

# 五个真实指标业务 Pipeline
bazel run //src/cli:illuminator -- \
  run --config "$PWD/illuminator.yaml.example" --duration 3

# 列出完整业务 Pipeline 类型
bazel run //src/cli:illuminator -- pipelines

# 指定进程 on-CPU 分析，需要内核能力与权限
bazel run //src/cli:illuminator --config=ebpf -- profile \
  --pid 1234 --duration 5 --sample-hz 49 --output /tmp/on_cpu.folded
```

`run --source system_cpu` 保留简写参数，source 的值现在表示业务 Pipeline type。录制文件为 NDJSON `.ilr` v1。默认构建的 On-CPU 后端明确报告不可用；eBPF 测试构建不等于真实 attach 验证。

## API 4 配置

```yaml
api_version: 4
engine:
  process_pool_threads: 2
  sink_pool_threads: 2
pipelines:
  - id: cpu
    type: system_cpu
    config: {interval_ms: 1000, per_cpu: true}
    outputs:
      - id: file
        type: recording
        config: {feature_name: cpu, output_dir: ./data, auto_start: true}
```

每个 Pipeline 子类拥有采集组件、业务状态和输出；基类统一生命周期，内部执行器提供调度。Pipeline 内部处理顺序写在业务代码中，配置不再组装任意步骤链。旧 API 1/2 插件链与 API 3 Module 配置/动态库需要迁移，见 [迁移说明](docs/core-architecture/05-data-performance-and-migration.md)。

## 内置能力

| 完整业务 Pipeline | 内容 |
| --- | --- |
| `system_cpu` | 总计/每 CPU 使用率、load、可选频率 |
| `system_memory` | 内存、swap、cache |
| `system_disk` | 每设备计数、IOPS、吞吐、利用率 |
| `system_network` | 每接口 RX/TX 计数与速率 |
| `process_cpu` | 进程 CPU%、RSS、线程数与状态 |
| `on_cpu_profile` | eBPF 采样、增量窗口、内部符号化 |

输出类型有 `recording`（ILR）和 `folded_stack`（折叠栈）。`stack_symbolizer` 是 On-CPU 内部复用组件，不作为可独立启停的业务暴露。

## 代码布局

| 目录 | 职责 |
| --- | --- |
| `src/core` | Pipeline 基类/事件协议、私有执行器、输出协议、事件后端、线程池、数据与配置 |
| `src/pipelines` | 具体 Pipeline 子类、直接管理器、API 4 动态扩展 SDK |
| `src/collectors` | 普通 `/proc` 与 eBPF 采集组件 |
| `src/processing` | 普通符号化等处理工具 |
| `src/outputs` | 录制和折叠栈异步输出 |
| `src/ebpf_common` | BPF 工具、能力探测和构建规则 |
| `src/storage` | 独立 SQLite 后端 |
| `src/cli` | 宿主与命令行示例 |

## 文档与限制

- [完整架构总览](docs/core-architecture-redesign.md)
- [开源架构研究](docs/core-architecture/01-research-and-current-state.md)
- [执行顺序、预算与生命周期](docs/core-architecture/02-runtime-and-scheduling.md)
- [Pipeline 开发与平台边界](docs/core-architecture/03-pipeline-contract-and-platform.md)
- [配置、管理接口与前后端接入](docs/core-architecture/04-control-config-hotplug.md)
- [数据、预算与迁移](docs/core-architecture/05-data-performance-and-migration.md)
- [Pipeline 与输出参考](docs/pipeline-reference.md)
- [eBPF On-CPU](docs/ebpf-on-cpu-profile.md)
- [测试指南](docs/testing.md)
- [实施状态与已知限制](docs/implementation-status.md)

同一 Pipeline 串行可能产生队头阻塞；ProcessPool 中的 `/proc` 和符号读取也可能变慢。有界输出会按配置丢弃，未实现持久化重试/WAL、Pipeline 内部并行、全局内存准入或前后端服务。会话 complete 表示运行时排空结果，不等价于数据介质持久性。

MIT License，见 [LICENSE](LICENSE)。
