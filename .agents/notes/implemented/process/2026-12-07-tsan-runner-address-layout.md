# Agent Note: TSan 在独立运行器上使用兼容的地址随机化范围

Status: implemented

## Problem

CI 的 `//src/core:watchdog_test` 在 TSan 初始化时报告 `FATAL: ThreadSanitizer: unexpected memory mapping`。LLVM 17 的 TSan 需要在固定的虚拟地址范围预留影子内存。较高的地址空间布局随机化（ASLR）位数可能让程序映射进入它的保留范围，导致测试启动即退出。本地 Ubuntu 20.04 主机的 `vm.mmap_rnd_bits` 为 28，同一测试配置通过。 [失败日志](https://github.com/Franch-Toast/illuminator/actions/runs/47829653203/job/146664885901#step:8:1) · [上游问题](https://github.com/google/sanitizers/issues/1716#issuecomment-2010399341)

## Decision

TSan 直接在独立的 GitHub 托管 `ubuntu-24.04` 虚拟机上运行，使用发行版提供的 Clang 17 和运行库。`vm.mmap_rnd_bits` 的权限为 `0600`，测试前以 `sudo -n sysctl` 读取原始值，再将其设为 28。ASan 继续在 Ubuntu 20.04 容器内运行。[CI 校验](../../../../.github/workflows/ci.yml) · [Linux 实现](https://github.com/torvalds/linux/blob/v6.11/kernel/sysctl.c#L2215-L2224)

## Alternatives considered

- **保留 Ubuntu 20.04 容器并升级 TSan 运行库**可以维持现有容器基线。新版在地址冲突时可尝试以关闭 ASLR 的方式重新执行，依赖容器允许修改进程的 personality，同时引入编译器版本迁移。独立虚拟机允许直接设定兼容的随机化范围，并沿用 Clang 17。 [LLVM 实现](https://github.com/llvm/llvm-project/pull/78351)

## Consequences

ASLR 位数调整仅作用于运行 TSan 的一次性虚拟机。TSan 使用 Ubuntu 24.04 的系统库，Ubuntu 20.04 兼容性继续由 GCC 与 ASan 任务覆盖。

## Verification

- `actionlint` 校验矩阵配置通过。GitHub runner 将空容器镜像值转换为空配置，TSan 因此在虚拟机中直接运行。 [Runner 实现](https://github.com/actions/runner/blob/main/src/Sdk/DTPipelines/Pipelines/ObjectTemplating/PipelineTemplateConverter.cs)
- 本地内核的 `vm.mmap_rnd_bits=28`。Ubuntu 20.04 下 TSan 全套 24 项通过，Ubuntu 24.04 用户空间用发行版 Clang 17 运行 `bazel test //src/core:watchdog_test --config=tsan --config=clang --runs_per_test=5`，连续 5 轮通过。
- 本地确认 `sudo -n sysctl vm.mmap_rnd_bits` 可读取原始值。托管虚拟机的检查入口是 GitHub Actions 中的 `sanitizers (tsan)`。[权限错误记录](https://github.com/Franch-Toast/illuminator/actions/runs/47868876244/job/146802552342)
