# Agent Note: ADR-014 插件采原始值，宿主集中计算聚合

Status: implemented

## Problem

如果各插件自行计算 rate，回绕、重置和窗口边界会出现多种口径。重连回补也难以共享统一基线。

## Decision

插件写入 L0 原始采样，`counter` 必须提交原始累计值。宿主的 L1 `Aggregator` 和 `MetricStore` 处理差分、重置、窗口 rollup、直方图与有界 retention，L2 在查询时降采样。聚合由专用 L1 车道消费，L3 持久化保留给后续 sink。 [MetricStore](../../../../src/runtime/metric_store.cc) · [Aggregator](../../../../src/data/aggregator.cc)

## Alternatives considered

- **插件自算 rate** 易于针对本数据源处理定制语义，但会重复实现和验证边界算法，宿主也难以重建统一的查询和回补口径。

## Consequences

新增采样插件只需解析和提交原始值。宿主负责聚合语义、CPU 与 retention 配额，插件不能先差分再标成累计量。有限历史允许本进程内回补，跨运行周期历史仍无持久化。

## Verification

`bazel test //src/data:data_test //src/server:runtime_integration_test`，结合[数据模型](../../../../docs/architecture/03-data-model.md)核对 counter reset 和窗口、查询与 retention。较长时间的 `since_ns` 回补仍待验证。
