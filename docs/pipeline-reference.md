# Pipeline 与输出参考

[返回总览](../README.md)。本文列出当前实现的内置业务 Pipeline、配置键、输出标签/字段和限制。

宿主以 Pipeline 子类管理配置和生命周期。子类在 OnEvent 中直接
调用成员采集器和处理工具的 Collect/Process 方法；输出通过 Output 的 Write/Flush 接口异步执行。

采集 Pipeline 遵循以下约定：

- `interval_ms` 为采集周期，范围 `50..60000`，默认 `1000`；
- 速率型业务首次采集建立基线，增量从第二个周期开始；system_memory 直接返回当前值；
- 计数器回退（进程重启、设备热插拔）时跳过本次速率，不输出负数；
- `Reconfigure` 成功后会丢弃旧基线，避免新旧口径混算；
- `Pause` 停止产生新批次，`Resume` 后重新建立基线；
- 非 Linux 平台 `CheckSupport()` 返回 `kUnavailable`。

## 指标数据形态

每个周期返回一个 `DataBatch(Type::kMetrics)`，元数据包含 `plugin` 与
`interval_ms`。每条 `Record.labels` 标识对象，`Record.fields` 保存数值。
数值字段按 double / int64 写入，标签与字符串字段由批次 Arena 托管。

## system_cpu

读取 `/proc/stat` 与 `/proc/loadavg`，按两次快照的 jiffies 差值计算占比。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interval_ms` | int | 1000 | 采集周期（毫秒） |
| `per_cpu` | bool | true | 是否输出每个 CPU 的记录 |
| `include_load` | bool | true | 在 `cpu=total` 记录上附加 load1/5/15 |
| `include_frequency` | bool | false | 读取 `/sys/.../scaling_cur_freq` 输出 MHz |

labels：`cpu=total` 或 `cpu=0`、`cpu=1`……

fields：`user_pct`、`system_pct`、`idle_pct`、`iowait_pct`、`irq_pct`、
`softirq_pct`、`steal_pct`、`busy_pct`、`total_jiffies_delta`；
开启 load 时还有 `load1`、`load5`、`load15`；开启频率时还有 `frequency_mhz`。

## system_memory

读取 `/proc/meminfo`。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interval_ms` | int | 1000 | 采集周期（毫秒） |
| `include_swap` | bool | true | 输出 swap 总量/空闲 |
| `include_cached` | bool | true | 输出 Buffers/Cached |

labels：`memory=system`。

fields：`total_bytes`、`free_bytes`、`available_bytes`、`used_bytes`、
`used_percent`、`dirty_bytes`、`writeback_bytes`、`slab_bytes`；
`include_cached` 时还有 `buffers_bytes`、`cached_bytes`；`include_swap` 时还有
`swap_total_bytes`、`swap_free_bytes`。`used_bytes` 按
`MemTotal - MemAvailable` 计算（无 MemAvailable 时回退为
`MemTotal - MemFree - Buffers - Cached`）。

本期不采集 cgroup v1/v2 内存。

## system_disk

读取 `/proc/diskstats`，使用扇区差值计算吞吐，扇区按 512 字节换算。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interval_ms` | int | 1000 | 采集周期（毫秒） |
| `devices` | list | 空 | 只采集列出的设备 |
| `exclude` | list | 空 | 排除的设备 |
| `include_partitions` | bool | false | 是否包含分区 |

分区识别覆盖 `sda1`、`nvme0n1p1`、`mmcblk0p1` 等常见命名。

labels：`device=<name>`。

fields：累计值 `reads`、`writes`、`sectors_read`、`sectors_written`、
`read_bytes`、`write_bytes`、`in_flight`；周期值 `read_bytes_per_sec`、
`write_bytes_per_sec`、`iops`、`io_util_percent`。网络块设备、loop/ram 等
虚拟设备默认不排除，由配置显式过滤。

## system_network

读取 `/proc/net/dev`。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interval_ms` | int | 1000 | 采集周期（毫秒） |
| `interfaces` | list | 空 | 只采集列出的接口 |
| `exclude` | list | 空 | 排除的接口 |
| `include_loopback` | bool | false | 是否包含 `lo` |

labels：`interface=<name>`。

fields：`rx_bytes`、`tx_bytes`、`rx_packets`、`tx_packets`、`rx_errors`、
`tx_errors`、`rx_dropped`、`tx_dropped`、`rx_fifo`、`tx_fifo`、`rx_frame`、
`collisions`、`carrier`；周期值 `rx_bytes_per_sec`、`tx_bytes_per_sec`、
`rx_packets_per_sec`、`tx_packets_per_sec`。

## process_cpu

扫描 `/proc/<pid>/stat`，用 `pid:starttime` 作为稳定身份，避免 PID 复用。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interval_ms` | int | 1000 | 采集周期（毫秒） |
| `target_pids` | list | 空 | 只观察这些 PID |
| `target_comms` | list | 空 | 只观察这些进程名 |
| `top_n` | int | 0 | 按 CPU 降序保留前 N 个（0 = 全部） |
| `threshold_percent` | double | 0 | 低于该 CPU% 的进程不输出 |
| `include_threads` | bool | false | 线程级采集；当前返回 `kUnimplemented` |

labels：`pid=<pid>`、`comm=<name>`、`key=<pid:starttime>`。

fields：`cpu_percent`、`user_percent`、`system_percent`、`rss_bytes`、
`vsize_bytes`、`threads`、`state`（单字符字符串）。

进程首次出现或计数器回退时只建立基线。`top_n` 与
`threshold_percent` 在输出前过滤，CPU% 以单核 100% 为基准，
多线程进程可能超过 100%。

## on_cpu_profile

基于 eBPF `perf_event` 的指定进程 on-CPU 采样，输出
`DataBatch(Type::kProfile)` + `StackSample`。详见
[eBPF on-CPU 采样](ebpf-on-cpu-profile.md)。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `sample_hz` | int | 49 | 采样频率，`1..999` |
| `target_pids` | list | 空 | 目标 PID；与 `target_names` 至少一个 |
| `target_names` | list | 空 | 目标 comm，最长 15 字符 |
| `stack_depth` | int | 127 | 用户/内核栈最大帧数，`1..127` |
| `user_stacks` | bool | true | 是否采集用户栈 |
| `kernel_stacks` | bool | true | 是否采集内核栈 |
| `stack_map_entries` | int | 16384 | 栈地址表上限 |
| `count_map_entries` | int | 16384 | 聚合计数表上限 |
| `mode` | string | aggregated | 仅支持 `aggregated` |
| `interval_ms` | int | 1000 | 用户态读取 map 的周期 |

不输出原始事件：内核按 `栈 ID` 累计计数，用户态每个周期读取快照并做差分。
`StackSample.stack` 顺序为 root→leaf。`Reconfigure` 返回
`kRequiresRestart`，采样参数修改后需要 Stop 宿主、ApplyConfig 新配置再 Start（单独 Stop/Start 不会改变配置）。

## On-CPU 内部组件：stack_symbolizer

这不是可独立注册/启停的业务，配置位于 `on_cpu_profile.config.symbolizer`。

将 `StackSample` 的地址解析为函数名和模块名，保留原始地址。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `resolve_user` | bool | true | 解析用户栈（`/proc/<pid>/maps` + ELF） |
| `resolve_kernel` | bool | true | 解析内核栈（`/proc/kallsyms`） |
| `demangle` | bool | true | C++ 符号 demangle |

用户栈解析需要目标进程可读、ELF 未完全 stripped；解析失败时保留
`0x...` 地址，不丢弃栈帧。`/proc/<pid>/maps` 缓存 5 秒，进程退出后回退到
地址形式。

## 输出：folded_stack

把 `StackSample` 聚合并写成 FlameGraph/speedscope 可消费的折叠栈文本。

| 配置键 | 类型 | 默认 | 说明 |
| --- | --- | --- | --- |
| `output` | string | `/tmp/on_cpu.folded` | 输出文件 |
| `output_dir` | string | `/tmp` | 未设置 `output` 时的目录 |
| `max_file_mb` | int | 0 | 文件大小上限（0 = 不限） |
| `include_kernel` | bool | true | 是否输出内核帧 |
| `include_user` | bool | true | 是否输出用户帧 |
| `min_count` | int | 1 | 小于该计数的栈不输出 |
| `sort` | bool | true | Flush 时按计数排序 |
| `stack_order` | string | root_first | `root_first` 或 `leaf_first` |

默认行格式：`comm;main;worker;leaf 123`。多批次先聚合，`Flush` 时统一写出；
`Stop` 会先 Flush 再关闭文件。符号缺失的帧写成 `0x<hex>`。

## 输出：recording

接受任意类型批次，按 `.ilr` v1 NDJSON 格式异步落盘。配置包含 feature_name（流名称）、output_dir、max_file_mb（默认 100）、auto_start（默认 false）。CLI 程序化运行会设置 auto_start=true。结束输入事件先刷新，Stop 关闭文件。文件路径和已写批次数在停止后的资源快照中可查询。

所有终端输出由 Pipeline 通过 SinkPool 串行调用，只有只读批次视图；数据队列满时按引擎配置丢弃并计数，不承诺无损。

## 类与目录映射

`src/pipelines/metric_pipeline.h` 定义 MetricPipeline 模板和五个指标子类；
`src/pipelines/on_cpu_profile_pipeline.h` 定义 OnCpuProfilePipeline。
这些子类拥有组件，PipelineManager 不再额外创建 Module 或 Workflow。
资源钩子、注册方式与所有权要求见 [Pipeline 开发](core-architecture/03-pipeline-contract-and-platform.md)。
