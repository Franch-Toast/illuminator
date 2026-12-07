# Agent Note: ADR-016 WS 写入串行、对外 epoch ns 与 series_id 不复用

Status: implemented

## Problem

按连接启动 writer 会把线程数与连接数绑定。复用已删除的 ID 时，旧批次可能引用新 owner 的字典条目。采样和查询若各自推断时间基准，客户端无法稳定对时。

## Decision

- WS 每连接使用 Asio `strand` 和单在途 `async_write`，共用 server 线程。发送队列受 `ws_queue_bytes` 和 `ws_queue_frames` 限制，无法保留控制帧时关闭连接。写出时分配 seq，同一连接按协议重同步。
- 宿主内部用 monotonic 时钟，L1 通过 `steady_anchor_ns` 与 `epoch_anchor_ns` 转换。REST 和 WS 对外使用 epoch ns。相对时间编码偏移保留，绝对时间数组随转换重写。前端用 HELLO 中的服务器时间和 `performance.now()` 建立接收锚点。
- `series_id` 在进程内单调分配，不回收复用。前端按 series 所属实例隔离，连接恢复后按字典与订阅协议同步。ID 空间耗尽返回 `IL_ERR_QUOTA`。

## Alternatives considered

- **每连接一条 writer 线程** 容易理解、天然串行，连接规模上升会同步增加线程、栈和调度开销。
- **复用 ID，并排空队列后重绑** 节省 u32 空间，需要跨发布队列、通过网络的旧帧和客户端字典增加排空及重绑定时序。

## Consequences

WS 写并发和待发内存均有界；实现需在连接状态机内维护 RESYNC、字典和重订阅。时间轴与 REST/日志可对齐，跨层不得重复转换。超长运行遇到 ID 上限时需评估引入 run ID 或重启进程。

## Verification

`bazel test //src/server:ws_test //src/data:data_test` 与 `pnpm -C web test`。服务端与前端共用 [WS v2 HELLO 样本](../../../../web/src/tests/fixtures/ws-v2-hello.hex)。 [会话实现](../../../../src/server/ws/session.cc) · [协议文档](../../../../docs/architecture/03-data-model.md)
