# 03 · 数据模型与传输协议

> 读者：实现 `src/data`、`src/server/ws` 的工程师，以及需要解析 WS 帧的前端工程师。
> 前置：[02-plugin-abi.md](02-plugin-abi.md) 的 batch 写入接口；[01-runtime.md](01-runtime.md) 的背压语义。
> 本文定义 series 字典、五种值类型编码、batch 与 WS 帧的字节布局、分层聚合与降采样、订阅协议与 RESYNC。

## 1. 设计目标

| 目标 | 手段 |
|------|------|
| 热路径不分配、不哈希 | 列式 chunk + `series_id`（u32），数据点只带 id |
| 内存布局与线缆同构 | WS DATA 帧 payload 与内存 batch 同构，前端 `TypedArray` 直读 |
| 类型安全 | 五种类型各自固定值编码，类型在字典中声明一次 |
| 可降级 | 慢客户端丢「最旧 DATA」而不是丢连接；缺口用 RESYNC 显式暴露 |
| 基数可控 | `max_series_per_instance` + 超限拒绝 + 计数器 |

## 2. Series 字典

### 2.1 条目定义

```
SeriesEntry {
  u32  series_id;    // 宿主分配，进程内单调递增、不复用
  u32  instance_id;  // 所属实例的 stream_id（= REST 快照里的 stream_id）
  u8   value_type;   // il_value_type
  str  metric;       // 例 "cpu.usage"
  str  unit;         // 例 "percent" / "bytes" / "count" / "per_second"；可为空
  [str key, str value] * n_labels   // 已按 key 字典序排序，保证同一逻辑 series 稳定
}
```

- **唯一性键**：`(metric, sorted(labels))`。宿主在 `batch_series` 中做查找，命中则返回已有 id。
- **分配时机**：只能在 `step()` / `stop()` 的 batch 调用中出现；不允许异步注册。
- **生命周期**：`series_id` 在实例存活期间不变，实例销毁后**不归还、不复用**——进程内单调分配，直到 u32 耗尽（按配额错误处理，见 §2.2）。这样旧 DATA 永远不会落到新 owner 名下；前端仍应按 `(instance_id, series_id)` 绑定，不要跨 session 缓存 id。
- **单位不参与唯一性**：同一 metric 的 unit 由 `metric_schema_json` 声明一次；若两次声明不一致，第二次返回 `IL_ERR_CONFIG`。

### 2.2 基数保护

| 限额 | 默认 | 配置键 | 超限行为 |
|------|------|--------|----------|
| 每实例 series 数 | 20 000 | `data.max_series_per_instance` | `batch_series` 返回 `IL_ERR_QUOTA`，`series_overflow++`，该次写入被丢弃 |
| 每 series 标签数 | 16 | 固定 | 返回 `IL_ERR_INVALID_ARG` |
| 单标签 key 长度 | 64 B | 固定 | 返回 `IL_ERR_INVALID_ARG` |
| 单标签 value 长度 | 256 B | 固定 | 返回 `IL_ERR_INVALID_ARG` |
| 全局 series 数 | 200 000 | `data.max_series_total` | 新 series 创建失败，实例进入背压 |

溢出是**可观测的失败**，不是静默丢弃：`series_overflow` 经 REST 快照与 WS EVENT 上报，前端在实例卡片上显示「标签基数超限」。典型触发场景是插件把 PID、路径、请求 URL 当标签值——这是插件缺陷，不是宿主需要兜底的设计。

## 3. 五种类型编码

| 类型 | 语义 | 值编码 | 聚合 | 一期使用方 |
|------|------|--------|------|-----------|
| `counter` | 单调累计 | `u64` | 差分→rate，含回绕/重置检测 | `cpu_proc`（jiffies）；`cpu_ebpf` 属二期 |
| `gauge` | 瞬时值 | `f64` | last / min / max / avg | `cpu_proc`（占用率）、负载 |
| `histogram` | 桶计数 | `u64[n_buckets]`，桶边界由 `metric_schema_json` 声明一次 | 逐桶求和合并 | 预留（一期无插件产出） |
| `event` | 离散点 | `ts + name + (key,value)* + optional f64` | 计数/采样 | 状态变更、丢弃告警 |
| `profile` | 栈采样 | `stack_id + tid + count` | 按栈聚合 | **v1.0 仅保留类型与能力位，无写入 API** |

### 3.1 counter 的 rate 计算与重置检测

```
Δt = t_now - t_prev
if v_now >= v_prev:
    rate = (v_now - v_prev) / Δt
else:
    # 计数器回退：进程重启 / CPU 热插拔 / 32 位回绕
    rate = v_now / Δt          # 假设从 0 重起，只统计新值
    counter_reset++            # 该 series 的重置计数
```

- 回退一律按「重置」处理，不做 u64 回绕补偿（32 位回绕在 1 s 采样间隔下需要 > 4 GHz 的计数增速，实际不会发生；而误判回绕会把重启造成的尖峰放大 2³² 倍）。
- 第一个点没有 rate，只入 retention（用于后续差分），`rate` 序列从第二个点开始。
- rate 的单位是「每秒」，不随查询窗口改变。

### 3.2 gauge 聚合

- L1 保留原始点（`last` 语义）+ 每个 rollup 窗口的 `min/max/avg/sum/last`；
- L2 查询降采样时，同一桶内取 `min`、`max`、`avg` 三元组，前端按图表类型选择呈现（折线用 `avg`，极值带用 `min/max`），避免「取平均把尖峰抹平」。

### 3.3 histogram

- 桶边界在 `metric_schema_json` 中声明（如 `[1,5,10,50,100,500,+Inf]`），运行期不可变；
- 合并 = 逐桶 `u64` 相加；
- 查询返回累计桶（cumulative）而非增量，前端直接算分位数。

### 3.4 event

- 一期只用于**宿主诊断事件**（`notify()`）与实例状态变更，插件业务事件暂不产出；
- 值可以是纯计数（`has_value=0`）或带一个数值（`has_value=1`）。

### 3.5 profile（预留）

- 编码预留为 `stack_id + tid + count`，栈通过 `raw addr → symbol` 字典单独下发；
- v1.0 **没有** `batch_append_profile`；`IL_CAP_PROFILE` 位在头文件中定义但插件不应置位（置位不会被拒载，只会记一条告警，且插件实际拿不到写入 API——见 02 §9 的 K4）；
- 二期实现时按 ABI 尾部追加规则加入 `batch_append_profile`，不破坏 v1。

## 4. Batch 布局（内存与线缆同构）

所有字段小端（LE），8 字节对齐。

### 4.1 BatchHeader（32 B）

| 偏移 | 类型 | 字段 | 说明 |
|------|------|------|------|
| 0 | `u32` | `magic` | `'I','L','B','1'` = 0x31424C49 |
| 4 | `u16` | `version` | 1 |
| 6 | `u16` | `kind` | 1=metrics 2=events 3=profiles |
| 8 | `u32` | `chunk_count` | 后续 chunk 个数 |
| 12 | `u32` | `payload_bytes` | 所有 chunk 长度之和（含各自头部与 padding） |
| 16 | `u64` | `base_ts_ns` | 本批次所有 `delta` 编码的时间基准（= 本批最早点的绝对时间） |
| 24 | `u32` | `flags` | bit0 = 本批含丢弃样本；bit1 = 本批为最终批（实例停止） |
| 28 | `u32` | `reserved` | 0 |

**两处 `flags` 的关系**：`BatchHeader.flags`（偏移 24）属于**批次语义**，由数据面在 `batch_commit` 时置位；WS `FrameHeader.flags`（§6.1，偏移 12）属于**WS 传输层**（丢弃、最终批、降采样等帧级标记）。二者独立定义、同一帧内可以不同值：服务端把批次置位**映射**到帧置位后下发，接收方只按帧头 flags 决策，不回头解析 `BatchHeader.flags` 做控制；反之修改帧置位不改变批内容。前端实现按此约定只读帧头 `flags`（`web/src/ws/protocol.ts:104`）。

### 4.2 ChunkHeader（16 B）+ 负载

| 偏移 | 类型 | 字段 | 说明 |
|------|------|------|------|
| 0 | `u32` | `series_id` | 字典 id |
| 4 | `u32` | `count` | 本 chunk 的点数（> 0） |
| 8 | `u32` | `chunk_bytes` | 整个 chunk 的字节数，含 16 B 头与尾部 padding |
| 12 | `u8` | `ts_encoding` | 0 = `delta_u32_us`（相对 `base_ts_ns`，单位 µs）；1 = `abs_u64_ns` |
| 13 | `u8` | `value_type` | `il_value_type`，必须与字典一致 |
| 14 | `u16` | `reserved` | 0 |

负载紧跟头部：

```
ts 数组：count 个 u32（delta，µs）或 count 个 u64（绝对 ns）
        起始偏移 = 16
values ：起始偏移 = 16 + align8(ts_bytes)          # ts 数组按 8 字节对齐填充
        每点宽度：counter=8, gauge=8, histogram=8*n_buckets, event=变长, profile=预留
padding：chunk 末尾补 0 到 8 字节边界；chunk_bytes 含 padding
```

- 定周期 counter 的典型开销：`16 B` 头摊薄到 N 点 + `4 B` delta + `8 B` value ≈ **12 B/点**（N ≥ 8 时）。对比旧 `DataBatch` 每点一个哈希节点 + `variant`，降低一个数量级。
- 同一 chunk 内时间必须非递减；跨 chunk 允许交错（不同 series 的采样时刻不同）。
- `delta_u32_us` 的表示上限约 4294 s（`2^32 µs`），该上限只在**单批跨度**内比较，与批的总字节数无关：一期 `batch_begin` 的 `max_bytes` 受 `scheduler.step_budget_bytes`（默认 64 KiB）约束，一批只承载单个 `step()` 的采样，跨度是采样周期量级，达不到 4294 s。若二期允许跨 step 合并批次或把 `max_bytes` 放大到 `backpressure.max_bytes`（4 MiB），必须先复核「单批时间跨度 ≤ 4294 s」这条前提，否则要回退到 `abs_u64_ns` 编码。若插件写入的 `ts_ns` 早于 `base_ts_ns`，`batch_commit` 返回 `IL_ERR_INVALID_ARG`。

### 4.3 容量与预算换算

| 量 | 计算 | 默认 |
|----|------|------|
| 单次 `step` 可写字节 | `scheduler.step_budget_bytes` | 64 KiB ≈ 5 400 个 counter 点 |
| 单实例未消费批次 | `backpressure.max_bytes` | 4 MiB ≈ 340 000 点 |
| 每 series retention | `data.retention_points` | 600 点（1 Hz 采样 ≈ 10 分钟） |
| L1 内存估算 | series 数 × retention × 16 B | 20 000 × 600 × 16 ≈ 192 MiB 上限，实际由活跃 series 数决定 |

## 5. 分层：采样 / 聚合 / 降采样 / 持久化

| 层 | 位置 | 职责 | 不做 |
|----|------|------|------|
| **L0 采样** | 插件 | 按自身节奏取原始值（读 `/proc`、drain eBPF ring），写入 batch | 不算 rate、不做窗口对齐、不判断语义 |
| **L1 聚合** | `src/data/aggregator` | counter→rate、rollup 窗口对齐、min/max/avg/last/sum、histogram 合并、retention 环 | 不做查询形态的降采样 |
| **L2 查询** | `src/server/query` | 区间查询按 `max_points` 分桶（min/max/avg）、多实例合并、排序 | 不改写 L1 数据 |
| **L3 持久化** | sink 插件（一期空） | 原始 batch 落盘供离线分析 | 一期无实现 |

### 5.1 L1 细节

- **时间域**：内部采样使用 monotonic 时间，L1 以同一对 `steady_anchor_ns` 和 `epoch_anchor_ns` 对齐发布批次与查询历史。REST 指标查询和 WS 数据流对外使用 epoch ns。诊断及生命周期事件在 runtime 发布时转换。下游直接使用已经换算的时间戳。
- **窗口**：`data.rollup_windows: [1, 10, 60]`（秒），对齐到 `epoch_ns / window`，窗口内聚合，窗口结束后写入 retention。
- **retention**：每个 `(series, window)` 一个环形缓冲，容量 `retention_points`（默认 600）。满了覆盖最旧点，不阻塞写入。
- **写入路径**：`batch_commit` 后由 worker 线程（或专门的聚合任务）消费，不在 Reactor 上做。
- **断线重连**：客户端带 `since_ns` 订阅时，L1 直接从 retention 回补，最多 `retention_points × window` 秒的基线；超出范围的部分靠 L2 查询接口补齐。

## 6. WS 帧格式

### 6.1 FrameHeader（16 B，LE）

| 偏移 | 类型 | 字段 | 说明 |
|------|------|------|------|
| 0 | `u8[2]` | `magic` | `'I','L'` |
| 2 | `u8` | `proto_version` | **2**（当前生产版本；必须与 HELLO 的 `proto_version` 一致，否则 `protocol_incompatible`） |
| 3 | `u8` | `type` | 见下表 |
| 4 | `u32` | `seq` | 每条连接的两个方向独立计数，各自从 1 开始，逐帧递增 |
| 8 | `u32` | `payload_len` | 负载字节数（不含 16 B 头） |
| 12 | `u32` | `flags` | 见 §6.3 |

| type | 名称 | 方向 |
|------|------|------|
| 1 | HELLO | server → client |
| 2 | DICT | server → client |
| 3 | DATA | server → client |
| 4 | EVENT | server → client |
| 5 | PING | 双向 |
| 6 | PONG | 双向 |
| 7 | SUBSCRIBE | client → server |
| 8 | RESYNC | server → client（客户端也可发，见 §7.3） |

### 6.2 各类型负载

```text
HELLO (server→client)
  u16 proto_version; u16 reserved; u64 session_id; u64 server_time_ns;
  u32 capabilities; u32 heartbeat_ms;                // 默认 heartbeat_ms = 5000
  // proto_version = 2，与 16 B 帧头 offset 2 的字节必须一致；全部时间戳为 epoch ns

DICT (server→client)
  u32 entry_count;
  entry[]: u32 series_id; u32 instance_id; u8 value_type; u8 entry_flags;
           u16 name_len; name...; u16 unit_len; unit...;
           u16 label_count; (u16 klen; k...; u16 vlen; v...)*
  // instance_id = REST 快照中的 stream_id
  // entry_flags: bit0 = 删除该 series；bit1 = 本帧未发完，后续还有 DICT 帧
  // 单帧上限 4 MiB，超出按 entry 边界拆分；结束帧为 entry_count=0 且 flags=0

DATA (server→client)
  与内存 batch 同构：BatchHeader + Chunk[]（见 §4）
  flags bit0: 本帧包含丢弃样本      bit1: 本帧为最终批
  时间戳由 L1 统一转换为 epoch ns（见 §5.1）

EVENT (server→client)
  u8 severity; u8 reserved[3]; u32 instance_id;       // instance_id = stream_id；0 表示全局
  u64 ts_ns; u16 code_len; code...; u16 msg_len; msg...

SUBSCRIBE (client→server)
  u32 instance_count;  u32 instance_ids[instance_count];
  u32 metric_count;    (u16 len; metric...)[metric_count];
  u32 cadence_ms;      // 期望推送节奏，最小 100
  u32 max_points;      // 单帧最大点数，默认 2000
  u64 since_ns;        // 0 = 只订阅未来；非 0 = 先回补 retention 基线（epoch ns）

RESYNC (server→client)
  u32 reason;          // 1 = seq 缺口  2 = 发送队列溢出  3 = 字典失效/客户端请求  4 = 实例重启
  u64 last_good_seq;   // 0 表示尚无确认的序号
  u32 dropped_data_frames;

PING / PONG
  u64 ts_ns;           // 用于 RTT 测量；任一端收到后回对应的 PONG/PING
```

### 6.3 flags 位定义

| 位 | 含义 | 出现帧类型 |
|----|------|-----------|
| 0 | 本帧含丢弃样本（`dropped_* > 0`） | DATA |
| 1 | 本帧为最终批（实例停止前的最后一次提交） | DATA |
| 2 | 本帧为压缩/合并后的降采样结果（L2） | DATA |
| 3–31 | 保留，必须为 0 | — |

## 7. 订阅协议与丢失语义

### 7.1 连接建立

```
client → server :  WebSocket 握手 /api/v1/stream
server → client :  HELLO（seq=1）
server → client :  DICT（从 seq=2 开始，可能多帧，最后发送空 DICT）
client → server :  SUBSCRIBE（seq=1，instance_ids, metrics, cadence_ms, max_points, since_ns）
server → client :  DICT（since_ns 回补涉及的增量条目）→ DATA*  → 之后按 cadence 推送
```

- **每连接一个 asio strand + 单在途 `async_write`**（server 车道），负责从该连接的有界发送队列取帧并写 socket；同一时刻只有一个在途写，等价于「串行写」但不占独立线程；
- 同一订阅的多个连接各自独立队列，互不影响；
- 客户端收到 HELLO 和字典终帧后发送首个 SUBSCRIBE。发生重连时，双方从 1 重新计数。
- 服务端收到 SUBSCRIBE 后开始推送 DATA。

### 7.2 发送队列与慢订阅者

| 参数 | 默认 | 配置键 |
|------|------|--------|
| 队列字节上限 | 4 MiB | `server.ws_queue_bytes` |
| 队列帧数上限 | 2 000 | `server.ws_queue_frames` |
| 心跳间隔 | 5 000 ms | 固定 |

溢出时的丢弃规则（按优先级从低到高淘汰）：

1. **DATA 帧**（可丢，先丢最旧的）；
2. 绝不丢 DICT / EVENT / HELLO / RESYNC / PONG。

每次丢弃 `dropped_data_frames++`，并立即置该连接 `need_resync=true`：下一个可写窗口先发一个 RESYNC 帧，再继续发送队列中剩余的数据。**不做静默补洞**——补洞会让前端把「缺失区间的线性插值」当成真实数据展示，这是本设计明确拒绝的失败模式。

三条限额之外，若单连接在 `5 × heartbeat_ms` 内持续溢出，服务端主动关闭该连接（`1008 policy_violation`），客户端重连后重新订阅。

### 7.3 客户端侧缺口检测

```
期望 seq 初始为 1，接收后推进到该帧的 seq + 1
收到的 seq 小于期望值时忽略旧帧
收到的 seq 大于期望值时标记数据缺口，并发送 RESYNC(last_good_seq = 最近一次连续收到的序号)
收到服务端的 RESYNC 后，下一帧按 RESYNC 帧头的 seq + 1 接收
全量 DICT 同步完成后发送 SUBSCRIBE(since_ns = 最后一个可信点的时间)
```

- `seq` 是**每连接**的，不是每订阅的；只在真正写帧时分配，因此 RESYNC 不会插到旧 DATA 之前；
- **RESYNC 之后必须重新 `SUBSCRIBE`**（reason 3/4 时服务端会主动推全量 DICT 再等新的 SUBSCRIBE）：完成在途写 → 淘汰并计数待发 DATA → 发 RESYNC → 推全量 DICT（空字典也发 `entry_count=0` 的终帧）→ 收到新 SUBSCRIBE → 回补或进入 live；DICT 同步期间不发 DATA；
- 前端在 gap 区间画灰底 +「数据缺口」标记，而不是连线。这是 05 前端的强制要求。

### 7.4 协议不变量

| 不变量 | 理由 |
|--------|------|
| `seq` 单调 +1，无回绕（u32 ≈ 49 天 @ 1 kHz） | 客户端可 O(1) 检测缺口 |
| DICT 必须先于引用该 `series_id` 的 DATA 帧 | 客户端无需猜测类型 |
| DATA 帧内 chunk 时间有序、`series_id` 在字典中存在 | 解码器可直接 memcpy |
| 连接关闭前尽量发出 `flags.bit1`（最终批） | 前端能区分「暂停」和「断线」 |
| 任何丢弃都必须体现在 `dropped_*` 或 RESYNC 中 | 可观测性硬要求 |

## 8. 查询接口与降采样（L2）

`GET /api/v1/metrics?instance=&metric=&from=&to=&step=&max_points=`

- 返回 JSON（控制面查询，不走 WS 二进制）；`series` 数组 + `points` 数组；
- `from`/`to`/`step` 为 epoch 纳秒；`max_points`（默认 2 000，上限 2 000）触发分桶；
- 每桶输出 `{t, min, max, avg, last, count}`，前端按图表类型选择；
- 多实例合并：同一 `(metric, labels)` 跨实例时按 `instance` 分组成独立 series，不做隐式求和（求和会让用户误以为在看集群总量）；
- 面板级的 `query.exclude_labels`（如 `{cpu:"total"}`）是**前端过滤**，在 `web/src/panels/model.ts` 生效；`/metrics` 当前没有同名查询参数，默认行为不变。

## 9. 未覆盖与待验证

- **V8（待验证）**：`batch_commit` 到大 Aggregator 的交接路径是否需要在 worker 内做批合并（当前设计是一次 commit 一次消费）；已做 100 实例 × 1 Hz + 50 WS 短压测（0.305 核 / 32.5 MiB / 丢弃 0），更长时间未测。
- 未覆盖：L2 的时序对齐策略（不同实例采样相位不同）——一期按各自时间戳返回，不做重采样。
- 未覆盖：event 的 interned 字符串表（一期事件量极低，直接传 UTF-8）。
- profile 的符号化链路完全未设计（一期不做）。

## 实现状态（2026-11-28）

> 口径：`//src/data`、`//src/server/ws`、`//src/server:server` 与前端解码器均已实现；WS 协议版本为 **v2**（`web/src/ws/protocol.ts` 保留 v1 分支仅用于 fixture 回归）。本文第 6–8 章以服务端实际编码为准。

### 已实现

| 文档章节 | 实现 | 位置 / 目标 |
|----------|------|-------------|
| §2.1 Series 字典 | `SeriesRegistry` + per-instance `Instance`；`(metric, sorted(labels))` 唯一化；条目含 `instance`（stream_id）；`next_id` 进程内单调，u32 耗尽返回配额错误 | `src/data/series_registry.h:26-50`、`src/data/series_registry.cc:157-179` |
| §2.2 基数保护 | `Limits{max_series_per_instance=20000, max_series_total=200000}`；超限返回 `IL_ERR_QUOTA` 并计 `series_overflow` | `src/data/series_registry.h:39-41`、`:63`；`src/data/batch_builder.cc` |
| §3 counter / gauge / histogram | 差分 + 回退即重置；L1 保留 last + 窗口 `min/max/avg/sum/last`；histogram 逐桶合并 | `src/data/aggregator.h:12-43`、`:77`；`src/data/codec.cc` |
| §4 Batch 布局 | 32 B `BatchHeader` + 16 B `ChunkHeader`，小端、8 字节对齐，`delta_u32_us` / `abs_u64_ns` 两种时间编码 | `src/data/codec.h:12-24`、`src/data/codec.cc` |
| §5 L1 聚合与时间域 | `Aggregator::consume` 单写者消费；monotonic → epoch 用单锚点转换（`epoch_anchor_ns`/`steady_anchor_ns`），`delta_us` 只改基准、absolute 重写时间数组 | `src/data/aggregator.h:52-53`、`:79-90`；`src/data/aggregator.cc:75-90`、`:141` |
| §5 L2 查询降采样 | `Downsampler::sample(...)` 按桶输出，`GET /api/v1/metrics` 已接线 | `src/data/downsampler.h`、`src/runtime/metric_store.cc` |
| §6 WS 帧协议 v2 | 16 B 头（offset2=2）、HELLO(v2)、DICT（含 `instance_id`）、DATA、EVENT、RESYNC、PING/PONG 的编码与解析 | `src/server/ws/frames.cc`、`src/server/ws/frames.h:34-55` |
| §6.2 DICT 分批 | 单帧按 entry 边界拆分，`entry_flags` bit1 表示还有后续；空字典发 `entry_count=0` 终帧 | `src/server/ws/session.cc:234-252` |
| §7.1 连接建立 | HELLO → 全量 DICT → 等 SUBSCRIBE → 回补/live；每连接 strand + 单 `async_write` | `src/server/ws/session.cc:96-106`、`:399-420` |
| §7.2 慢订阅者 | 连接有界队列（`ws_queue_bytes`/`ws_queue_frames`），队列满丢最旧 DATA 并置 RESYNC；控制帧不丢 | `src/server/ws/session.h:6-26`、`src/server/ws/session.cc:182-231` |
| §7.3 缺口与 RESYNC | 前端 `Sequence` 期望值、gap 判定；服务端 reason 3/4 后主动推全量 DICT 再等新 SUBSCRIBE | `web/src/ws/sequence.ts`、`src/server/ws/session.cc:375-392` |
| §8 查询接口 | JSON 返回、按 instance 分组、`max_points` 分桶 | `src/runtime/metric_store.cc` |

L1 通过 `MetricStore` 消费批次。聚合校验后，`data::Codec` 就地完成时间域转换，再通过发布接口发送不可变批次。相对时间编码的偏移保持原样。C++ WS 编码与 TS 解码共用 `web/src/tests/fixtures/ws-v2-hello.hex` 验证握手首帧。

### 未实现 / 未验证

| 条目 | 归属 | 说明 |
|------|------|------|
| §3.4 event 的 chunk 编码 | 一期非目标 | Codec 只编码 `kind=1`（metrics）；状态变更与诊断走 WS EVENT 帧，不进 batch |
| §3.5 profile 编码 | 一期非目标 | 无 `batch_append_profile`；前端只有面板类型占位与回落 |
| §5 L3 持久化 | 一期非目标 | 无 sink 实现 |
| §7.1 `since_ns` 回补 | 待验证 | 协议与 `Hub` 有界历史已接；跨 run 历史不支持 |
| `/metrics` 的 `exclude_labels` | 前端生效 | 服务端没有该查询参数，面板过滤只在 `web/src/panels/model.ts` 完成 |
| **V7（峰值内存）/ V8（交接成本）** | 未实测 | 仅做 100 实例 × 1 Hz + 50 WS 短压测（0.305 核 / 32.5 MiB / 丢弃 0） |

### 与文档不一致的实现选择

| 项 | 文档 | 实现 | 收口方 |
|----|------|------|--------|
| 提交路径的复制 | §1「零拷贝：数据写在宿主预分配 arena，提交时只转移指针」 | slab 内先有暂存列，`commit` 时由 `Codec::encode` 编码进 wire 区——写入期有一次「暂存列 → wire 区」复制，零拷贝只在提交后成立 | data 层；消除复制需改成边写边编码 |
| BatchHeader `kind` | §4.1 定义 `1=metrics 2=events 3=profiles` | 编码固定写 `kMetrics=1`，解码要求等于 1 | 与上一条同因；event 走 EVENT 帧 |
| WS 版本默认值 | 旧文档写 `proto_version=1` | 生产只发/收 v2；v1 仅 decoder fixture 回归 | 文档已改（§6.1） |
| `series_id` 复用 | 旧文档写「实例销毁后 id 归还回收池、可能复用」 | 进程内单调不复用，u32 耗尽按配额错误 | 文档已改（§2.1） |
| `exclude_labels` 的位置 | 最终方案写「`/metrics` 同步支持同名参数」 | 仅前端 panel 层过滤，服务端未实现参数 | 文档按实现记录；是否补服务端参数待裁决 |
