# Agent Note: ADR-012 REST 控制面与 WebSocket 二进制数据面分离

Status: implemented

## Problem

运行期修改配置需要表达异步操作、竞争和幂等。高频采样流需要有界背压与明确的恢复语义。两条链路的吞吐、生命周期和调用方不同。

## Decision

控制面使用 REST `/api/v1`。异步变更返回 `202` 和 operation `Location`，幂等重放、冲突及条件更新用 HTTP 语义表达。实例保有 `desired_revision` 和 `applied_revision`，配置 PATCH 使用 revision 或 `If-Match` 并在执行前复核。`src/control` 管命令与状态，runtime 在 management 线程执行，server 负责传输适配并读取公开视图。

数据面使用 WS v2 二进制帧，16 B 帧头承载每连接序号。发送队列达到上限时淘汰最旧 DATA，并显式通知 `RESYNC`。字典同步与重新订阅的时序见[数据模型](../../../../docs/architecture/03-data-model.md)和 [ADR-016](2026-11-28-adr-016-ws-invariants.md)。

## Alternatives considered

- **全部走 WS RPC** 只需一条连接，项目得自行定义请求关联、条件更新、错误、缓存和幂等。
- **REST 配合 SSE** 接入简单，SSE 的文本通道会引入二进制的 base64 编码与解析开销。

## Consequences

运维脚本和前端可用标准 HTTP 语义驱动操作，数据面可独立限流。实现需要同时维护 operation/幂等状态和 WS 帧协议、队列及订阅恢复。调用方通过 operation 和版本区分“收到命令”与“应用成功”。

## Verification

`bazel test //src/control:commands_test //src/server:control_test //src/server:runtime_integration_test //src/server:ws_test` 与 `scripts/check_architecture_deps.sh`。长时间、高频负载下的真实收益和尾延迟仍待量化（V9）。 [控制面规格](../../../../docs/architecture/04-control-plane.md)
