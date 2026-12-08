# Agent Note: ADR-002 HTTP 与 WebSocket 共用 Boost.Beast 和 Asio

Status: implemented

## Problem

REST 与 WS 需要在既有 BCR 和 C++ 工具链内运行。慢订阅者的积压需要可观测、可限制，连接数也不能直接决定线程数。

## Decision

服务端用 BCR 的 Boost.Beast 和 Boost.Asio 1.90.0，将 HTTP/1.1 和 WS 放在同一 `io_context`，每连接自行维护有界写队列。项目优先控制发送背压；当前负载规模下，HTTP 解析吞吐也没有成为选型依据。单次写入的并发语义见 [ADR-012](2026-11-26-adr-012-rest-control-ws-data.md)。

## Alternatives considered

- **`cpp-httplib`** 可从 BCR 获取，接入简单。原评审中的 WS 路径采用每连接线程且缺少可查询的内部发送积压，要拿到背压控制得重写关键路径。
- **`uWebSockets`** 有吞吐优势。原工具链基线缺少 BCR 封装且本机 GCC 9.4 不能满足 C++20 要求，要额外维护构建适配。

## Consequences

HTTP 与 WS 复用线程和传输库，服务器能精确限制每个订阅者的待发数据。项目自行维护路由、`problem+json`、写队列、心跳与关闭。传输库的替换成本和 REST/WS 契约可以分别评估。

## Verification

`bazel test //src/server:http_test //src/server:ws_test` 检查两个传输入口。GCC 9.4 下的编译开销与产物体积仍待量化（V1）。 [依赖定义](../../../../MODULE.bazel) · [控制面规格](../../../../docs/architecture/04-control-plane.md)
