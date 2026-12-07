# Agent Note: ADR-001 插件卸载默认使用 auto

Status: implemented

## Problem

同进程动态库卸载后，残留线程、TLS 析构、`__cxa_atexit` 和已登记回调都可能访问已解除映射的代码。热更新需要回收旧库，同时需要在无法证明安全时保留句柄。

## Decision

`unload_policy` 默认 `auto`。引用计数归零后，[Loader](../../../../src/plugin/loader.cc) 在 `collect()` 检查 5 000 ms 宽限期及在途调用、回调撤销屏障、arena 引用等判据。通过后真正 `dlclose`，有风险时进入 `quarantine` 并保留原因位掩码。另有只驻留的 `quarantine` 与供开发和诊断使用的 `strict`。`strict` 跳过宽限期，安全判据失败时报告失败。

## Alternatives considered

- **始终 `quarantine`** 可以避开卸载引发的崩溃，反复换版会累积驻留映射。
- **始终 `strict`** 可及时回收映射，残留调用踩到已卸载代码的风险难以在生产接受。

## Consequences

- 安全路径可以回收句柄，放弃回收时有 `quarantine_reason` 可诊断。驻留上限默认 32，达到上限会拒绝新的加载。
- 宿主承担引用、generation、`cancel_all` 屏障及隔离状态的维护。宽限期由 `collect()` 惰性检查；调度频率决定实际回收时间。

## Verification

`bazel test //src/plugin:plugin_test //src/plugin:host_services_test` 覆盖卸载判据、回调屏障和 1 000 次 `strict` 循环。glibc 2.31 上 10 000 次 ASAN 长循环仍待验证（V6）。若实测失败率较高，重新评审默认 `quarantine`。 [ABI 与卸载](../../../../docs/architecture/02-plugin-abi.md#62-卸载策略-unload_policy)
