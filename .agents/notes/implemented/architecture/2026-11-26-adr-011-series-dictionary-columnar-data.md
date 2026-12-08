# Agent Note: ADR-011 采样数据使用 series 字典和类型化列式批次

Status: implemented

## Problem

旧行式 `DataBatch` 为每个采样点重复存储 metric 名和标签，还要处理哈希表、分配和变体类型。周期性监控会反复付出同样的开销。

## Decision

宿主在 `batch_series` 中分配 `series_id`，列式批次以该 ID 关联类型化 payload，服务端通过 WS DICT 发送字典，并在订阅恢复时重推所需条目。metrics 批次包含 counter、gauge、histogram。当前诊断与状态事件独立走 WS EVENT，profile 编码为预留项。 [数据布局和字典时序](../../../../docs/architecture/03-data-model.md)

`series_id` 在进程内单调分配，实例销毁后也不回收。待发队列或客户端仍可能持有旧 DATA，复用 ID 会让旧帧引用新实例的字典条目。客户端按实例区分 series，并随连接恢复同步字典和订阅。u32 ID 空间耗尽时返回 `IL_ERR_QUOTA`。

## Alternatives considered

- **继续用行式变体** 对任意字段最灵活，每点重复标签，且在热路径上重复构造 map 和变体。
- **以通用 Protobuf 承载数据帧** 可复用 schema 和编码生态，也会引入逐帧解析和前端运行时。固定类型的周期采样可以直接读取类型化数组。
- **复用 ID 并排空队列后重绑** 可以节省 u32 空间，但需要协调发布队列、在途帧和客户端字典的排空与重绑顺序。

## Consequences

字典减少重复元数据，读取端按列解码数值。宿主必须限制每实例和全局基数，前端必须先获得字典才能消费相关数据。事件属性的表达范围受当前协议限制，复杂嵌套结构和 profile 需要显式扩展。

进程内分配过的 ID 会持续占用编号空间。长期运行触及上限时，评估引入 run ID 或重启进程。

## Verification

`bazel test //src/data:data_test //src/server:ws_test`，前端用 `pnpm -C web test` 检查字典和二进制解码。 [SeriesRegistry](../../../../src/data/series_registry.cc) · [WS 协议测试](../../../../web/src/tests/stream.test.ts)
