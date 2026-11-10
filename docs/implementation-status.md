# 实施状态与已知限制

[架构总览](core-architecture-redesign.md)。本文件描述实际代码，不把未来方向当成已交付能力。

## 已实现

- API 3 以完整业务模块为扩展、配置和管理单位；移除通用 Plugin 角色与节点链。
- 核心只依赖 Workflow/Output 协议，不依赖具体业务实现。
- 普通采集组件位于 collectors，处理工具位于 processing，异步输出位于 outputs，业务工厂与管理器位于 modules。
- Pipeline 只绑定一个完整工作流；单在途、有界事件 FIFO、业务进度续跑和跨模块共享线程池。
- ProcessPool + SinkPool，默认各 2 worker；单 EventLoop 和单管理线程；无 CollectPool、ProcessThread 或公开 TimerWheel。
- Linux epoll/eventfd/timerfd 后端；fd one-shot、就绪合并、满队列保留标记和旧回调代际隔离。
- 每输出连接独立有界 FIFO；Write/Flush 按序执行，发布批次只读，丢弃计数可观察。
- 暂停、恢复、旧配置 Flush、版本校验、整模块启停/移除、异步 operation id 和非阻塞快照。
- 安全停止、EndInput 最后窗口、输出排空、超时保留资源、清理失败可重试。
- 进程内会话编号、起止时间、排空结果和批次元信息关联。
- 5 个 `/proc` 指标业务及 On-CPU 采样/符号化模块；录制与 folded 输出。
- API 3 模块 SO 加载与库句柄生命周期；拒绝旧插件符号/不兼容版本。

## 验证范围

本次改造完成后的验证结果：

| 验证 | 结果 |
| --- | --- |
| `bazel build //src/...` | 全量构建成功 |
| 普通全量测试 | 28 / 28 测试目标通过 |
| ASan 全量测试 | 28 / 28 测试目标通过 |
| TSan 全量测试 | 28 / 28 测试目标通过；本机使用 GCC 11 TSan 运行时 |
| eBPF 配置全量测试 | 28 / 28 测试目标通过，包含探针/skeleton 构建 |
| 五个真实 /proc 指标模块 | 每个录制非空，运行时 errors=0、completion=complete |
| 录制身份关联 | 每批 metadata 包含 module_id/session_id，配置版本写入 ILR |
| 文档与格式 | 本地文档链接、变更 C++ 格式、shell 语法、git diff --check 通过 |

测试包含真实 API 3 SO、旧插件拒绝、CLI 录制内容和 SIGTERM。eBPF 单元测试使用 fake backend，不加载内核探针；**未执行特权 attach**，不能从 skeleton 构建成功推导目标采样环境可用。命令见 [测试指南](testing.md)。

## 限制

| 项目 | 当前状态 |
| --- | --- |
| 模块内部事件并行 | 默认串行；没有自动分片/重排/合并 |
| 非阻塞保证 | 主池仍可能读取 /proc、ELF、符号；时间预算不能中断长调用 |
| 全局内存上限 | managed_memory_bytes 仅预留；业务缓存与输出聚合尚无统一硬限额 |
| 输出可靠性 | 有界丢弃；没有 WAL、重试或 fsync 级交付保证 |
| 输出失败隔离 | 输出错误使所属模块失败；其他模块继续 |
| 完成证明 | complete 只代表执行设施排空与已记录错误/丢弃结果 |
| 热配置 | 部分 /proc 参数可更新；On-CPU 采样参数需要重建配置 |
| 运行期拓扑 | 支持完整模块启停/移除；新增/重建须全局 Stop + ApplyConfig |
| 历史操作 | 进程内保存操作结果，尚无持久化/过期清理策略 |
| 资源快照 | 静默点缓存，不逐请求执行资源方法 |
| 前后端 | 有 C++ 管理快照和操作接口，未提供 HTTP/WebSocket/UI |
| 跨平台 | Linux 已实现；QNX 等后端尚未实现 |
| 进程隔离 | 没有独立业务进程执行器，不隔离恶意/永久阻塞模块 |

## 架构验收要点

对新增业务审查以下事实：内部普通调用是否直接表达顺序，是否只有一个工作流绑定，Yield 是否保存进度而非重放，Flush/EndInput 是否在最终数据之后，发布后是否还修改批次，以及停止失败时资源是否仍有效。

不要把诊断阶段恢复为可独立管理 Plugin，也不要为了可视化预先增加通用 DAG 执行引擎。
