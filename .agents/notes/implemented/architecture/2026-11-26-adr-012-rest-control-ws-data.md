# Agent Note: ADR-012 REST 控制面与 WebSocket 二进制数据面分离

Status: implemented

## Problem

运行期修改配置需要表达异步操作、竞争和幂等。高频采样流需要有界背压与明确的恢复语义。两条链路的吞吐、生命周期和调用方不同。

## Decision

控制面使用 REST `/api/v1`。异步变更返回 `202` 和 operation `Location`，幂等重放、冲突及条件更新用 HTTP 语义表达。实例保有 `desired_revision` 和 `applied_revision`，配置 PATCH 使用 revision 或 `If-Match` 并在执行前复核。`src/control` 管命令与状态，runtime 在 management 线程执行，server 负责传输适配并读取公开视图。

数据面使用 WS v2 二进制帧。连接共用 server 线程，每连接使用 Asio `strand` 且只允许一个在途 `async_write`。16 B 帧头的每连接 `seq` 在取帧写出时分配。发送队列受 `ws_queue_bytes` 和 `ws_queue_frames` 限制，优先淘汰最旧 DATA，无法保留控制帧时以 1008 关闭连接。重同步等待在途写完成，清理待发 DATA 后发送 `RESYNC` 和全量 DICT，再等待重新订阅。[时间域](../../../../docs/architecture/03-data-model.md#51-l1-细节) · [订阅与重同步](../../../../docs/architecture/03-data-model.md#7-订阅协议与丢失语义)

## Alternatives considered

- **全部走 WS RPC** 只需一条连接，项目得自行定义请求关联、条件更新、错误、缓存和幂等。
- **REST 配合 SSE** 接入简单，SSE 的文本通道会引入二进制的 base64 编码与解析开销。
- **每连接一条 writer 线程** 可以通过单线程直接实现串行写，连接数增长时会同步增加线程、栈内存和调度开销。

## Consequences

运维脚本和前端可用标准 HTTP 语义驱动操作，数据面可独立限流。实现需要同时维护 operation/幂等状态和 WS 帧协议、队列及订阅恢复。调用方通过 operation 和版本区分“收到命令”与“应用成功”。

## Verification

`bazel test //src/control:commands_test //src/server:control_test //src/server:runtime_integration_test //src/server:ws_test` 与 `scripts/check_architecture_deps.sh`。前后端用 [WS v2 HELLO 样本](../../../../web/src/tests/fixtures/ws-v2-hello.hex)核对解码。长时间、高频负载下的真实收益和尾延迟仍待量化（V9）。[控制面规格](../../../../docs/architecture/04-control-plane.md)
