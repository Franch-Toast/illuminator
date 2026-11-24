# 02 执行、顺序与生命周期

[架构总览](../core-architecture-redesign.md)。实现见 `src/core/engine/pipeline.{h,cc}`、`detail/pipeline_executor.{h,cc}`、`pipeline_event.h`、`output.h`。

## 一次业务事件怎样执行

EventLoop 将定时或 fd 就绪通知转换成 `PipelineEvent`。通知回调只入队，不在事件线程采集或写文件。`Pipeline::Trigger` 和 `Enqueue` 也进入同一 FIFO。入队成功表示接受处理，不表示最终写盘成功。

Pipeline 内部执行器的 `scheduled` 与 `waiting` 状态防止重复提交。空闲时提交一个 ProcessPool 任务，池满时通过原子“提交或注册容量唤醒”进入 waiting；等待不占 worker，不用轮询线程，也不丢弃已经接纳的任务。

worker 通过基类内部适配调用子类 `OnEvent(event, progress, output)`。子类可以在一个调用中完成所有普通业务步骤，也可以记录 `progress.stage`、`progress.batch` 和 `phase` 后调用 `Yield()`。Yield 表示当前事件未完成；执行设施优先续跑这个事件，再取后续业务事件。

默认 turn 最多 8 次业务回调、256 KiB 输入/保留进度成本或 250 μs。任何条件满足后重新排队。若尚有预算，下一段可以继续使用当前 worker。预算只在回调返回时检查，不保证 250 μs 内强制切走一个长调用。

```mermaid
sequenceDiagram
    participant E as EventLoop
    participant P as Pipeline
    participant W as ProcessPool worker
    participant S as SinkPool worker
    E->>P: collect 事件
    P->>W: 提交一个主任务
    W->>W: 读取计数、保存待符号化批次
    E->>P: flush 事件（排队）
    W->>P: Yield 保存进度
    P->>W: 预算允许则继续，否则重新排队
    W->>W: 同一事件符号化/业务聚合
    W->>S: 发布只读最终批次
    W->>W: 执行排队的 flush
    W->>S: FIFO 中追加输出 Flush
    W->>W: 可以执行下一次 collect
```

业务先采集后聚合的关系由 Pipeline 子类代码保证；一个后来的 Flush 不会跑到尚未完成的采集前面。队列顺序是成功入队的顺序，不是跨多个独立输入源的全局时间戳排序。

## fd 与时间事件

Linux EventLoop 使用 epoll 监听 fd，eventfd 唤醒 Post，timerfd 驱动最近定时期限，内部优先队列管理多个定时器。timerfd 是内核唤醒机制，时间轮是管理大量截止期的一种数据结构，两者并不等同。当前没有单独的 TimerWheel 公开组件。

Pipeline 对 readable 使用 one-shot；一次事件完成后 rearm。同一触发 id 的未完成通知合并，避免可读 fd 反复唤醒。队列满时保留一个就绪标记，待有容量再投递。子类须保证读取是有界且不会无限阻塞；声明就绪并不能保证随后的任意读取都不会阻塞。

停止/暂停通过 generation 使旧回调失效，撤销监听后才允许关闭 fd。即使旧回调已被取出，也不能给新一代运行状态投递事件。

## 异步输出

每个输出连接拥有一个 FIFO 和一个单在途任务，共享 SinkPool。不同输出可以并行；单输出的 Write 与 Flush 保持发布顺序。输出端仅获得 `ConstDataBatchPtr`，主流程发布后不得继续改动同一个对象。

输出满时按 `drop_newest` 或 `drop_oldest` 丢弃数据，控制标记不被普通丢弃策略移除。主流程可以继续采集，但必须通过 `output_dropped` 告知数据损失。多个输出不能跨连接保证原子交付，也不能保证完成时间顺序。

当前任一工作流/输出调用抛异常或返回错误，都会使所属 Pipeline 停止接纳输入。已接受的其他输出尽力排空。其他 Pipeline 实例不会因此停止。后续可按业务增加可降级输出策略，目前不提供自动重试。

## 生命周期和停止屏障

| 操作 | 实际步骤 |
| --- | --- |
| Start | 检查类型和平台，先启动输出，再启动业务资源，校验触发器，创建会话并注册事件 |
| Pause | 拒绝新输入、撤销触发器，等待主流程，暂停采样资源，等待输出，再暂停输出资源 |
| Resume | 恢复输出和业务资源，刷新触发器注册；未完整 Pause 不允许假装恢复成功 |
| Reconfigure | 在已暂停/停止点执行；运行中由管理器先暂停，旧配置 Flush 排空后更新，成功后递增版本，再按原状态恢复 |
| Stop | 拒绝输入、撤销触发器、等待主流程、静默采样、EndInput 处理最终窗口、输出 Flush/排空、关闭业务与输出资源 |

Stop 默认等待 5 秒；等待超时会保留执行器和资源，可重试。此时不能替换配置或关闭共享基础设施。同步资源方法本身没有强制中断机制，因此整体调用不能被理解为严格 5 秒返回保证。

使用 MakePipeline 的 deleter 在子类析构之前 Stop 并等待在途 C++ 调用安全结束，可能超过超时；基类析构不执行子类收尾。不可取消、永久阻塞的调用仍能使析构等待；需要硬隔离的第三方 SDK 应在未来使用进程隔离，而不是强制释放仍被 worker 使用的对象。

会话 `completion` 是 none / active / complete / incomplete。暂停不创建新会话，Stop 后重新 Start 创建新编号并重置本会话计数。排空完成且没有运行时错误和队列丢弃才是 complete；这并非持久化交付证明。

无限期限排空使用条件变量 wait，不将单调时钟最大值传入 wait_until，避免某些 C++17 标准库转换到系统时钟时溢出而占锁忙等。销毁回归在主流程阻塞时释放最后一个所有者，放行后检查续跑、最终窗口与资源钩子全部先于子类成员析构。
