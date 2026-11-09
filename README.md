# Illuminator

Illuminator 是一个可嵌入的 C++17 性能采集运行时：插件在固定线程池中按需执行，
同一插件实例逻辑串行；Pipeline 只负责数据路由，不再拥有专属处理线程。当前以
Linux 为首发平台，提供 5 个 `/proc` 指标插件和 1 个 eBPF on-CPU 采样插件。

```text
EventLoop / TimerWheel
        │ 定时或可读通知
        ▼
  CollectPool ── SourcePlugin::Collect()
        │
        ▼ AsyncChannel（条目 + 字节预算）
  ProcessPool ── Processor::Process / Aggregator::Add+Flush
        │
        ▼ AsyncChannel
   SinkPool ── SinkPlugin::Write / Flush
```

同一插件最多一个在途 turn；每个 turn 有 8 batches / 256 KiB / 250 μs 预算，
超出后让出线程并重新排队。下游优先启动、上游优先停止，停止前等待在途数据并
Flush，避免丢数据和悬空回调。

## 构建与验证

要求 Linux、Bazel 7.6.1（或 Bazelisk）、C++17 编译器、Python 3，以及
`libsqlite3-dev`。eBPF 构建额外需要 `clang`、`bpftool`、`libbpf-dev`、
`libelf-dev`、`zlib1g-dev`。Bazel 自动获取 spdlog、nlohmann/json、yaml-cpp 和
GoogleTest。

```bash
make check-env
make build
make test                  # 全量单元测试
make asan                  # AddressSanitizer
make tsan                  # ThreadSanitizer
```

## 快速运行

```bash
# 合成数据 Source → RecordingSink，无需 root
bazel run //src/cli:illuminator -- demo --duration 2

# 配置驱动的 5 条指标 Pipeline
bazel run //src/cli:illuminator -- \
  run --config "$PWD/illuminator.yaml.example" --duration 3

# 指定进程 on-CPU 折叠栈（需要 --config=ebpf 与权限）
bazel run //src/cli:illuminator -- profile \
  --pid 1234 --duration 5 --sample-hz 49 --output /tmp/on_cpu.folded
```

`demo` 的计数器是合成数据；`run --config` 才会启动真实采集插件。录制文件为
NDJSON（`.ilr` v1），默认写到配置中的 `global.data_dir`。

## 内置插件

| 插件 | 角色 | 输出 |
| --- | --- | --- |
| `system_cpu` | Source | 每 CPU/总计使用率、load、可选频率 |
| `system_memory` | Source | MemTotal/Free/Available/Used、Swap、Cache 等 |
| `system_disk` | Source | 每设备读写量、IOPS、吞吐、util%、in_flight |
| `system_network` | Source | 每接口 RX/TX 计数与速率 |
| `process_cpu` | Source | 进程 CPU%、RSS、线程数、state |
| `on_cpu_profile` | Source | 指定进程 on-CPU 栈（eBPF） |
| `recording` | Sink | NDJSON 录制 |
| `stack_symbolizer` | Processor | 地址 → 函数/模块 |
| `folded_stack` | Sink | FlameGraph 折叠栈文本 |

完整配置键、输出字段和限制见 [插件参考](docs/plugin-reference.md)。

## 配置

```yaml
api_version: 1
engine:
  collect_pool_threads: 2
  process_pool_threads: 2
  sink_pool_threads: 2

plugins:
  - id: cpu
    type: system_cpu
    config: {interval_ms: 1000, per_cpu: true}
  - id: out
    type: recording
    config: {feature_name: cpu, output_dir: ./data, auto_start: true}

pipelines:
  - name: system_cpu
    source: cpu
    sinks: [out]
```

约束：实例 id 唯一；一个实例只能在一个 Pipeline/角色中使用；每个 Pipeline 至少
一个 Sink；当前只支持 `run_mode: shared`（`dedicated` 返回未实现，`process`
明确拒绝）。未知配置键会被拒绝，避免拼写错误静默生效。

## eBPF on-CPU

默认构建不生成 BPF skeleton，`on_cpu_profile` 的 `CheckSupport()` 返回
`kUnavailable`，不会静默输出空数据。启用真实后端：

```bash
bazel build //src/cli:illuminator --config=ebpf
sudo scripts/ebpf_smoke.sh
```

真实采样需要 Linux + BTF + `CAP_BPF`/`CAP_PERFMON`（或 root），并受
`kernel.perf_event_paranoid` 限制。托管 CI 只做 skeleton 构建和非特权测试。
详见 [eBPF on-CPU 采样](docs/ebpf-on-cpu-profile.md)。

## 目录

| 路径 | 职责 |
| --- | --- |
| `src/core/common` | Status、ConfigValue、YAML、DataBatch、ProcFs、日志 |
| `src/core/engine` | Pipeline、EventLoop、AsyncChannel、PluginPool、基础设施 |
| `src/core/platform` | 平台后端（Linux epoll） |
| `src/core/memory` / `threading` | Arena、队列、带硬容量的 ThreadPool |
| `src/core/testing` | ManualClock、Latch、FakeProcFs、fixtures |
| `src/plugin/api` | Source/Processor/Aggregator/Sink 接口与插件类型 |
| `src/plugin/sources` | 5 个指标插件 + `on_cpu_profile` |
| `src/plugin/processors` / `sinks` | 符号化、折叠栈、录制 |
| `src/plugin/infra` | PluginRegistry、PluginManager、动态库加载 |
| `src/ebpf_common` | BPF 工具、能力探测与构建规则 |
| `src/storage` | SQLite 存储后端 |
| `src/cli` | `demo` / `run` / `profile` 等命令 |

## CI/CD

GitHub Actions 包含：

- `backend-build`：C++17 全量构建；
- `backend-test`：全量单元测试；
- `cli-smoke`：`demo` 与配置驱动运行；
- `ebpf-build`：安装 `bpftool`/clang，`--config=ebpf` 生成 skeleton，不 attach；
- `sanitizer-asan` / `sanitizer-tsan`：PR 深度检查；
- `ci-gate`：汇总阻断；
- `docker-build`：手动触发镜像构建；tag 推送走 `release.yml`。

安全扫描（CodeQL）在 `security.yml` 中每周运行。Docker 运行时镜像默认以非
root 用户启动，因此 eBPF 需要在编排层显式授予 capabilities。

## 文档

- [核心架构重设计](docs/core-architecture-redesign.md)
- [01 现状审阅与开源架构研究](docs/core-architecture/01-research-and-current-state.md)
- [02 插件调度、线程池与资源边界](docs/core-architecture/02-runtime-and-scheduling.md)
- [03 插件接口、扩展方式与跨平台](docs/core-architecture/03-plugin-contract-and-platform.md)
- [04 PluginManager、动态配置与热插拔](docs/core-architecture/04-control-config-hotplug.md)
- [05 DataBatch、性能预算与实施验收](docs/core-architecture/05-data-performance-and-migration.md)
- [插件参考](docs/plugin-reference.md)
- [eBPF on-CPU 采样](docs/ebpf-on-cpu-profile.md)
- [测试指南](docs/testing.md)
- [实施状态与已知限制](docs/implementation-status.md)

v3 历史设计文档维护在相邻的 Scriptorium 仓库；本仓库以当前实现和 v4 设计为准。

MIT License，见 [LICENSE](LICENSE)。
