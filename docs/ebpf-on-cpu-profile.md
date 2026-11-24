# eBPF on-CPU 采样

[返回总览](../README.md)。本文说明 `on_cpu_profile` Pipeline 的工作方式、权限要求、
输出格式与验证方法。对应的指标 Pipeline 见 [Pipeline 参考](pipeline-reference.md)。

## 1. 目标

采集**指定进程**的 on-CPU 栈，输出折叠栈文本供 FlameGraph、speedscope 或
其他离线工具消费。本期不生成 SVG/HTML，也不提供 Web 界面。

```text
perf_event (per target PID) → BPF stack traces → 聚合 HASH
        → 用户态周期差分 → StackSample → stack_symbolizer → folded_stack
```

## 2. attach 模型

- 每个目标 PID 调用一次 `perf_event_open(pid, cpu=-1, inherit=1)`；
- 通过 `PERF_EVENT_IOC_SET_BPF` 绑定 perf_event 类型的 BPF 程序；
- `inherit=1` 让目标进程创建的线程也进入采样；
- 目标进程退出或 perf fd 失效时后端 detach 并记录，不影响其他 PID；
- 不对全系统 attach，也不依赖 `bpf_get_current_pid_tgid` 之外的全量过滤。

BPF 程序位于
[`on_cpu_profile.bpf.c`](../src/collectors/on_cpu_profile/on_cpu_profile.bpf.c)，
使用 `BPF_PROG_TYPE_PERF_EVENT`：

1. 检查 collection gate；
2. 按 PID / comm 过滤；
3. `bpf_get_stackid` 分别获取内核栈和用户栈；
4. 以栈 ID 为键更新 `stack_counts`（累计计数）；
5. 更新 `meta_stats`。

内核不输出逐事件记录。用户态每个 `interval_ms` 读取一次 `stack_counts`
快照，与上一窗口做差分，因此并发更新不会因“读后清空”丢失；代价是
LRU/Map 满导致的淘汰会让该栈计数从新基线重新开始。

## 3. 构建模式

默认 CLI **不链接 libbpf，也不生成 skeleton**。全量构建/测试仍需要 libbpf 开发包来编译公共资源工具和历史 PID map 测试：

```bash
bazel build //src/...
```

此时 `on_cpu_profile` 使用不可用后端，`CheckSupport()` 返回
`kUnavailable`，错误信息提示使用 `--config=ebpf` 并检查权限；不会静默输出
空数据。

启用真实后端：

```bash
bazel build //src/collectors:on_cpu_profile --config=ebpf
```

`--config=ebpf` 等价于 `--define=illuminator_ebpf=true`，需要
`clang`、`bpftool`、`libbpf-dev`、`libelf-dev`、`zlib1g-dev`。skeleton 在
构建期生成，构建过程不加载、不 attach。

## 4. 权限与内核要求

运行真实采集需要：

- Linux 内核支持 BPF 与 perf_event（建议 5.8+，最低 4.14）；
- BTF：`/sys/kernel/btf/vmlinux` 存在；
- `CAP_BPF` + `CAP_PERFMON`（或 root）；
- `kernel.perf_event_paranoid <= 2`（非 root 场景通常需要放宽）；
- `kernel.unprivileged_bpf_disabled` 与容器 securityContext 允许 BPF。

容器示例：

```bash
docker run --rm \
  --cap-add=BPF --cap-add=PERFMON --cap-add=SYS_RESOURCE \
  -v /sys/kernel/btf:/sys/kernel/btf:ro \
  -v "$PWD/data:/var/lib/illuminator" \
  illuminator:<tag> profile --pid 1234 --duration 5 --output /tmp/on_cpu.folded
```

`CheckSupport()` 会逐项检查上述能力，失败时返回缺失项，不进入部分可用状态。

## 5. 配置与输出

```yaml
api_version: 4
pipelines:
  - id: on_cpu
    type: on_cpu_profile
    config:
      sample_hz: 49
      target_pids: [1234]
      user_stacks: true
      kernel_stacks: true
      stack_depth: 127
      symbolizer: {resolve_user: true, resolve_kernel: true, demangle: true}
    outputs:
      - id: folded
        type: folded_stack
        config: {output: /tmp/on_cpu.folded, stack_order: root_first, min_count: 1}
```

CLI 快捷方式：

```bash
bazel run //src/cli:illuminator --config=ebpf -- profile \
  --pid 1234 --duration 5 --sample-hz 49 --output /tmp/on_cpu.folded
```

输出行格式：

```text
comm;root_frame;...;leaf_frame count
```

- 默认 `stack_order: root_first`（FlameGraph/speedscope 标准）；
- `leaf_first` 兼容 `comm;leaf;...;root` 的历史 pprof 导出习惯；
- 未解析的帧输出 `0x<hex>`，不会丢弃；
- 默认同时包含用户栈和内核栈，可用 `include_user` / `include_kernel` 过滤；
- 相同栈在多个批次、多个 PID 间按最终折叠行合并（`comm` 相同即合并）。

## 6. 验证

非特权测试（普通 CI 运行）：

```bash
bazel test //src/collectors:on_cpu_profile_test
bazel test //src/outputs:folded_stack_test
bazel test //src/processing:stack_symbolizer_test
```

这些测试注入 fake 后端与 fixture，覆盖配置校验、`CheckSupport` 错误、
计数差分、栈顺序、符号化回退和折叠格式，不 attach 内核。

特权冒烟（root 或具备 `CAP_BPF`/`CAP_PERFMON` 的主机）：

```bash
sudo scripts/ebpf_smoke.sh
```

脚本会：

1. 检查 root/capabilities、`perf_event_paranoid`、BTF、bpftool；
2. 启动一个 CPU 自旋进程；
3. 构建 `--config=ebpf` 并运行 `profile`；
4. 断言折叠输出非空、包含 `;` 和计数；
5. 检查 CLI 正常结束并清理目标进程；脚本未逐 fd 验证内核资源泄漏。

托管 CI 只执行 `ebpf-build`（生成 skeleton，不加载）和非特权测试；真实
attach 需要特权环境，故意不放进 GitHub 托管 runner。

## 7. 已知限制

- 主路径是聚合 map + 用户态差分，不是逐事件流式输出；
- Map 满/LRU 淘汰会造成少量计数重置；
- 用户栈依赖 frame pointer 与可读 ELF，完全 stripped 的二进制只能看到地址；
- 内核符号依赖 `/proc/kallsyms` 权限；
- 本期不做 DWARF 内联展开、Java/Python 解释器栈展开；
- 不对不可信业务做进程隔离。

## 8. Pipeline 内顺序与最后窗口

OnCpuProfilePipeline 子类以成员方式拥有采样器和符号化器。工作流先读取累计计数并计算窗口增量，
保存批次作为续跑进度，再符号化并发布到输出 FIFO；下一个业务事件不能越过它。
Stop 先等主流程结束，关闭采样 gate，再通过 EndInput 读取最终差分并符号化，
输出 Flush 排在这些批次后，最后释放 perf/BPF 资源。

符号化中的 ELF/进程映射读取可能较慢，当前仍在 ProcessPool 上执行；
若后续成为瓶颈，需要显式的分片或异步解析协议，不能简单并发修改同一缓存。
