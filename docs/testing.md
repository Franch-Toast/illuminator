# 测试指南

[返回总览](../README.md)。本项目以确定性测试为主：使用注入时钟、假文件系统、
真实事件循环配合 promise/Gate 和 fake eBPF 后端，尽量避免 `sleep` 与对宿主状态的依赖。

## 1. 运行方式

```bash
# 全量
bazel test //src/... --test_output=errors

# 常用子集
bazel test //src/core/... --test_output=errors
bazel test //src/pipelines/... //src/collectors/... //src/processing/... //src/outputs/... --test_output=errors

# 单个测试
bazel test //src/collectors:system_cpu_test --test_output=all

# Sanitizer
bazel test //src/... --config=asan --test_output=errors
bazel test //src/... --config=tsan --test_output=errors

# 重新执行，忽略缓存
bazel test //src/... --nocache_test_results --test_timeout=120
```

`make test` / `make asan` / `make tsan` 是对应的快捷方式。

> TSan 在新内核上可能启动即报 `FATAL: ThreadSanitizer: unexpected memory
> mapping`，这是 ASLR 熵值（`vm.mmap_rnd_bits=32`）与 TSan 运行时的兼容问题，
> 不是被测代码的数据竞争。CI 在运行 TSan 前执行
> `sudo sysctl -w vm.mmap_rnd_bits=28`；本地运行同样需要该设置。

## 2. 确定性测试设施

| 设施 | 路径 | 用途 |
| --- | --- | --- |
| `ManualClock` | `src/core/testing/manual_clock.h` | 手动推进单调时间，验证速率/间隔逻辑 |
| `Latch` / Pipeline `Gate` | `src/core/testing/latch.h`、`src/core/engine/test/executor_test_support.h` | 阻塞/放行业务执行，验证停机和并发边界 |
| `FakeProcFs` | `src/core/testing/fake_proc_fs.h` | 注入 `/proc` 文件内容，采集 Pipeline 不依赖宿主 |
| `fixtures.h` | `src/core/testing/fixtures.h` | `/proc/stat`、`meminfo`、`diskstats`、`net/dev`、`/proc/<pid>/stat` 样例 |
| fake eBPF 后端 | `on_cpu_profile_test.cc` 内部 | 不加载 BPF 也能验证配置、差分和输出 |

采集 Pipeline 的测试模式：

1. 用 `FakeProcFs::SetFile()` 写入两份或多份 fixture；
2. 手动推进 `ManualClock`；
3. 调用 `Collect()`，断言第一轮为空、第二轮为预期增量；
4. 修改配置或调用 `Pause/Resume`，断言基线被重置；
5. 注入非法配置，断言返回结构化错误。

## 3. 测试矩阵

| 组件 | 测试 |
| --- | --- |
| 状态/配置/数据 | `status_test`、`config_test`、`yaml_config_test`、`data_batch_test` |
| 内存/线程 | `arena_test`、`lock_free_queue_test`、`thread_pool_test` |
| 引擎 | `async_channel_test`、`event_loop_test`、`infrastructure_manager_test`、`pid_manager_test` |
| 执行器原语 | `pipeline_integration_test`、`pipeline_dynamic_sink_test`、`pipeline_shutdown_test`、`stress_test` |
| 业务 Pipeline 与管理 | `pipeline_registry_test`、`pipeline_manager_test`、`pipeline_business_test` |
| 指标 Pipeline | `system_cpu_test`、`system_memory_test`、`system_disk_test`、`system_network_test`、`process_cpu_test` |
| eBPF/符号化/折叠 | `on_cpu_profile_test`、`stack_symbolizer_test`、`folded_stack_test`、`recording_sink_test` |
| 存储 | `sqlite_backend_test` |

## 4. 端到端冒烟

```bash
# 合成数据 Pipeline
bazel run //src/cli:illuminator -- demo --duration 1

# 配置驱动的 5 条指标 Pipeline
bazel run //src/cli:illuminator -- \
  run --config "$PWD/illuminator.yaml.example" --duration 2

# eBPF（需要 --config=ebpf + 权限）
sudo scripts/ebpf_smoke.sh
```

`cli-smoke` CI job 执行前两条；`ebpf_smoke.sh` 只在本机特权环境运行。

## 5. 测试编写约定

- 新增核心代码必须同时新增或扩展单测；
- 不依赖真实 `/proc`、真实时间、固定端口或 root；
- 并发测试使用 Latch/Gate 和明确的完成条件，不用固定 `sleep` 猜测时序；
- 断言错误时同时检查 `StatusCode` 与消息中的关键字段；
- eBPF 真实 attach 不作为单元测试前置条件。

## API 4 调度与管理回归

执行器原语测试覆盖单业务绑定、内部直接调用、跨 Pipeline 并行、业务窗口刷新、
只读异步输出、容量唤醒、显式业务进度续跑、fd one-shot、满队列就绪标记、
停止超时保留资源、输出移除和清理重试。关闭线程池回归使用 DrainAndStop 等待在途任务，队列为空本身不能作为任务已完成的断言。压力测试核对接纳/丢弃批次守恒。

PipelineManager 测试核对整条 Pipeline 启停/移除、新会话、配置版本二次校验、更新失败、
更新成功但恢复失败、工厂对象独立性，以及慢操作期间快照查询不阻塞。
业务子类测试覆盖最后引用释放时的安全排空与子类成员生命周期，以及 OnCpuProfilePipeline 真实组件组合、最后差分窗口。
CLI 冒烟覆盖真实 API 4 SO、旧符号及 API 3 版本拒绝、SIGTERM 和 ILR 内容校验。

本环境 GCC 9 的 TSan 链接文件不完整，可使用已安装的 GCC 11 运行时：

```bash
bazel test //src/... --config=tsan --linkopt=-B/usr/lib/gcc/x86_64-linux-gnu/11
```

eBPF 配置测试生成 skeleton 并运行 fake 后端回归，不等于执行特权 attach。
实际验证结果见 [实施状态](implementation-status.md)。
