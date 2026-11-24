// ============================================================================
// PipelineExecutor 调度实现：主 lane 绑定唯一业务回调，输出 lane 各绑定一个
// Output。 所有 lane 共享有界 FIFO/线程池准入逻辑；不再维护通用业务节点图。
// 状态由 shared_ptr 延长至 worker 返回；生命周期方法必须从管理线程调用，
// 不得从所属回调中同步 Stop/Pause 自己（会等待当前回调结束）。
// ============================================================================
#include "core/engine/detail/pipeline_executor.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace illuminator::detail {
namespace {
constexpr size_t kByteLimit = 4 * 1024 * 1024;
constexpr size_t kControlLimit = 256;
Status Error(StatusCode code, const std::string& text) {
    return Status::Error(code, text);
}
std::shared_ptr<ThreadPool> Fallback(bool sink) {
    static auto process = std::make_shared<ThreadPool>(2, "pipeline");
    static auto output = std::make_shared<ThreadPool>(2, "output");
    return sink ? output : process;
}
Status Call(const std::function<Status()>& fn) {
    try {
        return fn();
    } catch (const std::exception& e) {
        return Error(StatusCode::kInternal, e.what());
    } catch (...) {
        return Error(StatusCode::kInternal,
                     "callbacks threw an unknown exception");
    }
}
// 仅在实现内复用资源生命周期；业务回调和输出拥有不同的公开协议。
struct Endpoint {
    std::shared_ptr<ExecutorCallbacks> callbacks;
    std::shared_ptr<Output> output;
    Status Start() {
        return output ? output->Start() : Invoke(callbacks->start);
    }
    Status Pause() {
        return output ? output->Pause() : Invoke(callbacks->pause);
    }
    Status Resume() {
        return output ? output->Resume() : Invoke(callbacks->resume);
    }
    Status Stop() { return output ? output->Stop() : Invoke(callbacks->stop); }
    Status CheckSupport() {
        return output ? output->CheckSupport()
                      : Invoke(callbacks->check_support);
    }
    Status Reconfigure(const ConfigValue& c) {
        if (!callbacks || !callbacks->reconfigure)
            return Error(StatusCode::kRequiresRestart,
                         "configuration requires pipeline rebuild");
        return callbacks->reconfigure(c);
    }
    std::vector<PipelineTrigger> Triggers() const {
        return callbacks && callbacks->triggers
                   ? callbacks->triggers()
                   : std::vector<PipelineTrigger>{};
    }
    static Status Invoke(const std::function<Status()>& f) {
        return f ? f() : Status::Ok();
    }
};
struct Description {
    std::vector<DataBatch::Type> input_types, output_types;
};
bool Accepts(const Description& d, DataBatch::Type type) {
    return d.input_types.empty() ||
           std::find(d.input_types.begin(), d.input_types.end(), type) !=
               d.input_types.end();
}
std::atomic<uint64_t> next_session{1};
uint64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
}  // namespace

struct PipelineExecutor::State
    : std::enable_shared_from_this<PipelineExecutor::State> {
    struct Binding {
        std::string id;
        std::shared_ptr<Endpoint> resource;
        Description description;
        bool started = false;
        uint32_t revision = 1;
        uint32_t instance_version = 1;
    };
    // 一个事件及其业务进度。current 最多保存一个未完成事件，后来的事件
    // 留在 queue 中；输出 lane 仅保存 published，不提供可变 batch。
    struct Work {
        Work() = default;
        Work(PipelineEvent input) : event(std::move(input)) {}
        PipelineEvent event;
        PipelineProgress progress;
        ConstDataBatchPtr published;
        size_t cost() const {
            return (published ? published->RetainedBytes() : 0) +
                   (event.Data() ? event.Data()->RetainedBytes() : 0) +
                   (progress.batch && progress.batch != event.batch
                        ? progress.batch->RetainedBytes()
                        : 0);
        }
        bool control() const {
            return event.kind == PipelineEventKind::kFlush ||
                   event.kind == PipelineEventKind::kEndInput;
        }
    };
    // 一个顺序执行域。scheduled/waiting 互斥，空闲 lane 不占工作线程。
    struct Lane {
        std::deque<Work> queue, current;
        size_t bytes = 0, data_items = 0, control_items = 0;
        bool scheduled = false, waiting = false, closed = false;
        bool pressure = false;
        ThreadPool::WaiterId waiter = 0;
        std::shared_ptr<ThreadPool> pool;
        // 主 lane 只绑定一个完整业务回调；输出 lane 只绑定一个输出资源。
        Binding binding;
        bool bound = false;
    };
    struct Registration {
        EventLoop::Handle handle;
        bool timer;
    };
    std::string name;
    size_t capacity;
    DropPolicy policy;
    double high, low;
    // mutex 只保护队列/调度和快照；调用业务回调前释放，避免慢调用阻塞查询。
    mutable std::mutex mutex;
    // 生命周期串行锁可以跨排空等待，但 worker 不获取它，防止相互等待。
    std::mutex lifecycle_mutex;
    std::condition_variable cv;
    std::shared_ptr<Lane> main = std::make_shared<Lane>();
    std::vector<std::shared_ptr<Lane>> sinks;
    EventLoop* loop = nullptr;
    std::vector<Registration> registrations;
    std::set<uint64_t> pending_readable;
    std::map<uint64_t, EventLoop::Handle> readable_handles;
    std::map<uint64_t, Work> deferred_readable;
    ExecutionSnapshot stats;
    std::atomic<bool> accepting{false}, started{false}, failed{false},
        stopping{false}, paused{false};
    bool end_sent = false;
    // 触发器撤销后旧回调可能已被事件线程取出，generation 阻止其再次入队。
    uint64_t generation = 0;
    uint64_t next_sequence = 1;
    TurnBudget budget;
    // 停止后仅保存弱引用；运行期 lane 强持有执行器，确保超时不会悬空。
    std::weak_ptr<ThreadPool> configured_process, configured_sink;

    void UpdatePressureLocked(const std::shared_ptr<Lane>& lane) {
        const double ratio =
            std::max(static_cast<double>(lane->data_items) / capacity,
                     static_cast<double>(lane->bytes) / kByteLimit);
        if (ratio >= high)
            lane->pressure = true;
        else if (ratio <= low)
            lane->pressure = false;
    }

    bool IdleLocked() const {
        auto idle = [](const auto& lane) {
            return !lane->scheduled && !lane->waiting && lane->queue.empty() &&
                   lane->current.empty();
        };
        if (!idle(main))
            return false;
        for (auto& sink : sinks)
            if (!idle(sink))
                return false;
        return true;
    }
    void FailLocked(const std::string& node, const Status& status) {
        failed = true;
        accepting = false;
        ++stats.errors;
        stats.lifecycle = "failed";
        stats.last_error = node + ": " + status.ToString();
        // 主流程失败后不重放已执行业务；其他已接纳输出仍尽力排空。
        main->queue.clear();
        main->current.clear();
        main->bytes = 0;
        main->data_items = main->control_items = 0;
        main->pressure = false;
        pending_readable.clear();
        deferred_readable.clear();
        cv.notify_all();
    }
    // 调用方必须持 mutex。池容量判断和 waiter 注册在一个原子操作内完成，
    // 避免“发现满 → 容量释放 → 才注册通知”导致永久丢失唤醒。
    void ScheduleLocked(const std::shared_ptr<Lane>& lane) {
        if (lane->scheduled || lane->waiting ||
            (lane->queue.empty() && lane->current.empty()))
            return;
        auto self = shared_from_this();
        lane->scheduled = true;
        auto result = lane->pool->TrySubmitOrWait(
            [self, lane] { self->Run(lane); }, {1, 0}, {},
            [self, lane] {
                std::lock_guard<std::mutex> lock(self->mutex);
                lane->waiting = false;
                lane->waiter = 0;
                self->ScheduleLocked(lane);
                self->cv.notify_all();
            },
            &lane->waiter);
        if (result == ThreadPool::SubmitResult::kFull) {
            lane->scheduled = false;
            lane->waiting = true;
        } else if (result != ThreadPool::SubmitResult::kAccepted) {
            lane->scheduled = false;
            lane->queue.clear();
            lane->current.clear();
            lane->bytes = 0;
            lane->data_items = lane->control_items = 0;
            lane->pressure = false;
            FailLocked("executor",
                       Error(StatusCode::kUnavailable, "thread pool closed"));
        }
    }
    // 按项数和字节数双重准入；数据丢弃不移除控制标记。内部停止有保留通道。
    Status PushLocked(const std::shared_ptr<Lane>& lane, Work work,
                      bool internal = false) {
        if (lane->closed)
            return Error(StatusCode::kUnavailable, "connection closed");
        const size_t cost = work.cost();
        const bool control = work.control();
        if (control) {
            if (lane->control_items >= kControlLimit && !internal)
                return Error(StatusCode::kResourceExhausted,
                             "control backlog full");
        } else {
            auto full = [&] {
                return lane->data_items >= capacity ||
                       cost > kByteLimit - lane->bytes;
            };
            if (cost > kByteLimit) {
                DropLocked(lane, work);
                return Error(StatusCode::kResourceExhausted,
                             "batch exceeds byte budget");
            }
            while (full() && policy == DropPolicy::kDropOldest) {
                auto it =
                    std::find_if(lane->queue.begin(), lane->queue.end(),
                                 [](const Work& w) { return !w.control(); });
                if (it == lane->queue.end())
                    break;
                lane->bytes -= it->cost();
                --lane->data_items;
                DropLocked(lane, *it);
                lane->queue.erase(it);
            }
            if (full()) {
                DropLocked(lane, work);
                return Error(StatusCode::kResourceExhausted, "connection full");
            }
        }
        lane->bytes += cost;
        if (control)
            ++lane->control_items;
        else
            ++lane->data_items;
        lane->queue.push_back(std::move(work));
        UpdatePressureLocked(lane);
        ScheduleLocked(lane);
        return Status::Ok();
    }
    void DropLocked(const std::shared_ptr<Lane>& lane, const Work& work) {
        if (lane != main) {
            ++stats.output_dropped;
            return;
        }
        ++stats.dropped;
        if (work.event.kind == PipelineEventKind::kTimer)
            ++stats.missed_triggers;
        if (work.event.kind == PipelineEventKind::kReadable) {
            const auto key = work.event.trigger_id;
            pending_readable.erase(key);
            auto handle = readable_handles.find(key);
            if (accepting && handle != readable_handles.end())
                loop->Rearm(handle->second);
        }
    }
    // 发布给每个输出独立 FIFO；这里只读共享批次，不等待文件写入完成。
    void PublishLocked(const PipelineEvent& event) {
        for (auto& sink : sinks) {
            Work output;
            output.event = event.kind == PipelineEventKind::kData
                               ? PipelineEvent::Signal(PipelineEventKind::kData)
                               : event;
            output.published = event.Data();
            auto status = PushLocked(sink, std::move(output));
            if (!status.ok() && event.kind != PipelineEventKind::kData)
                FailLocked(sink->binding.id, status);
        }
        if (event.kind == PipelineEventKind::kData && event.Data()) {
            ++stats.batches;
            stats.records += event.Data()->Size();
        }
    }
    // 一个 turn 可以处理多个事件或多个业务续跑段；不逐组件提交线程池。
    // 只有回调返回后才检查时间预算，无法抢占正在阻塞的系统调用。
    void Run(const std::shared_ptr<Lane>& lane) {
        const auto deadline =
            std::chrono::steady_clock::now() + budget.max_time;
        size_t count = 0, bytes = 0;
        for (;;) {
            Work work;
            Binding endpoint;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (lane->current.empty() && !lane->queue.empty()) {
                    work = std::move(lane->queue.front());
                    lane->queue.pop_front();
                    lane->bytes -= work.cost();
                    if (work.control())
                        --lane->control_items;
                    else
                        --lane->data_items;
                    UpdatePressureLocked(lane);
                    stats.last_queue_delay_us =
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() -
                            work.event.timestamp)
                            .count();
                    lane->current.push_back(std::move(work));
                }
                if (lane->current.empty())
                    break;
                work = std::move(lane->current.front());
                lane->current.pop_front();
                endpoint = lane->binding;
                if (lane == main)
                    stats.current_phase = work.progress.phase.empty()
                                              ? endpoint.id
                                              : work.progress.phase;
            }
            bytes += work.cost();
            ++count;
            PipelineOutput output;
            work.progress.yielded = false;
            auto status = Call([&]() -> Status {
                if (lane != main) {
                    if (work.event.kind == PipelineEventKind::kData) {
                        if (work.published && !Accepts(endpoint.description,
                                                       work.published->type()))
                            return Error(StatusCode::kInvalidArgument,
                                         "incompatible output data type");
                        return endpoint.resource->output->Write(work.published);
                    }
                    return endpoint.resource->output->Flush();
                }
                return endpoint.resource->callbacks->run(work.event,
                                                         work.progress, output);
            });
            if (status.ok())
                status = output.status();
            auto emitted = output.Take();
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!status.ok()) {
                    FailLocked(endpoint.id, status);
                    if (lane != main) {
                        lane->queue.clear();
                        lane->current.clear();
                        lane->bytes = 0;
                        lane->data_items = lane->control_items = 0;
                        lane->pressure = false;
                        lane->closed = true;
                    }
                    break;
                }
                if (lane == main) {
                    if (failed && !work.control())
                        break;
                    for (auto& batch : emitted) {
                        const auto& types = endpoint.description.output_types;
                        if (!types.empty() &&
                            std::find(types.begin(), types.end(),
                                      batch->type()) == types.end()) {
                            FailLocked(
                                endpoint.id,
                                Error(StatusCode::kInvalidArgument,
                                      "incompatible callbacks output type"));
                            break;
                        }
                        if (batch->source_plugin_id().empty()) {
                            batch->SetSourceInfo(endpoint.id,
                                                 endpoint.instance_version,
                                                 endpoint.revision);
                            if ((batch->sequence() == 0 &&
                                 work.event.kind != PipelineEventKind::kData) ||
                                work.event.kind == PipelineEventKind::kTimer ||
                                work.event.kind == PipelineEventKind::kReadable)
                                batch->SetSequence(next_sequence++);
                        }
                        batch->SetProducerInfo(endpoint.id, endpoint.revision);
                        batch->SetMeta("pipeline_id", endpoint.id);
                        batch->SetMeta("session_id",
                                       std::to_string(stats.session_id));
                        batch->SetPipelineVersion(1);
                        PublishLocked(PipelineEvent::Data(std::move(batch)));
                    }
                    if (failed && !work.control())
                        break;
                    if (work.progress.yielded) {
                        if (work.cost() > kByteLimit) {
                            FailLocked(endpoint.id,
                                       Error(StatusCode::kResourceExhausted,
                                             "callbacks continuation exceeds "
                                             "byte budget"));
                            break;
                        }
                        // 同一事件的进度始终优先于队列头；让出线程不会重放已完成阶段。
                        lane->current.push_front(std::move(work));
                    } else {
                        if (work.control())
                            PublishLocked(work.event);
                        if (work.event.kind == PipelineEventKind::kTimer ||
                            work.event.kind == PipelineEventKind::kReadable)
                            stats.last_collection_ns = NowNs();
                        if (work.event.kind == PipelineEventKind::kReadable) {
                            const auto key = work.event.trigger_id;
                            pending_readable.erase(key);
                            auto handle = readable_handles.find(key);
                            if (accepting && handle != readable_handles.end())
                                loop->Rearm(handle->second);
                        }
                    }
                }
            }
            if (count >= budget.max_actions || bytes >= budget.max_bytes ||
                std::chrono::steady_clock::now() >= deadline)
                break;
        }
        std::lock_guard<std::mutex> lock(mutex);
        ++stats.turns;
        lane->scheduled = false;
        if (lane == main && !failed) {
            while (!deferred_readable.empty() && main->data_items < capacity) {
                auto it = deferred_readable.begin();
                auto work = std::move(it->second);
                deferred_readable.erase(it);
                PushLocked(main, std::move(work));
            }
        }
        if (lane == main)
            stats.current_phase.clear();
        ScheduleLocked(lane);
        cv.notify_all();
    }
    // fd one-shot 在业务回调完成后才重新启用；FIFO 满时保留一个就绪标记。
    Status Post(PipelineEvent event, uint64_t version) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!accepting || generation != version)
            return Error(StatusCode::kUnavailable,
                         "pipeline not accepting input");
        const auto key = event.trigger_id;
        if (event.kind == PipelineEventKind::kReadable &&
            !pending_readable.insert(key).second)
            return Status::Ok();
        if (event.kind == PipelineEventKind::kReadable &&
            main->data_items >= capacity && readable_handles.count(key)) {
            deferred_readable[key] = Work{std::move(event)};
            return Status::Ok();
        }
        return PushLocked(main, Work{std::move(event)});
    }
    // 无限等待必须使用 wait：部分 C++17 标准库会把 steady_clock::max
    // 转换为 system_clock 而溢出，使 wait_until 忙等且无法释放状态锁。
    template <typename Predicate>
    bool WaitFor(std::chrono::steady_clock::time_point deadline,
                 Predicate idle) {
        std::unique_lock<std::mutex> lock(mutex);
        if (deadline == std::chrono::steady_clock::time_point::max()) {
            cv.wait(lock, idle);
            return true;
        }
        return cv.wait_until(lock, deadline, idle);
    }
    bool WaitMain(std::chrono::steady_clock::time_point deadline) {
        return WaitFor(deadline, [&] {
            return !main->scheduled && !main->waiting && main->queue.empty() &&
                   main->current.empty();
        });
    }
    bool Wait(std::chrono::steady_clock::time_point deadline) {
        return WaitFor(deadline, [&] { return IdleLocked(); });
    }
    // 撤销定时器/fd 后清理合并标记；必须先停止准入并推进 generation。
    Status Unregister() {
        Status result;
        for (const auto& r : registrations) {
            auto status =
                r.timer ? loop->CancelTimer(r.handle) : loop->Unwatch(r.handle);
            if (!status.ok() && status.code() != StatusCode::kNotFound)
                result = status;
        }
        registrations.clear();
        {
            std::lock_guard<std::mutex> lock(mutex);
            readable_handles.clear();
            pending_readable.clear();
            deferred_readable.clear();
        }
        return result;
    }
    Status Register() {
        if (!loop)
            return Status::Ok();
        const auto version = generation;
        std::weak_ptr<State> weak = shared_from_this();
        // 同一 Pipeline
        // 等截止期时先注册采集，再注册窗口刷新；实际顺序以入队为准。
        for (bool flush : {false, true}) {
            for (auto trigger : main->binding.resource->Triggers()) {
                if ((trigger.event == PipelineEventKind::kFlush) != flush)
                    continue;
                auto callback = [weak, trigger, version] {
                    if (auto self = weak.lock()) {
                        auto st = self->Post(
                            PipelineEvent::Signal(trigger.event, trigger.id),
                            version);
                        if (!st.ok() &&
                            trigger.event == PipelineEventKind::kFlush &&
                            st.code() != StatusCode::kUnavailable) {
                            std::lock_guard<std::mutex> lock(self->mutex);
                            self->FailLocked("flush trigger", st);
                        }
                    }
                };
                if (trigger.event == PipelineEventKind::kReadable) {
                    EventLoop::Handle handle = 0;
                    std::lock_guard<std::mutex> lock(mutex);
                    auto st =
                        loop->Watch(&handle, trigger.fd,
                                    EventBits::kReadable | EventBits::kOneShot,
                                    [callback](EventBits) { callback(); });
                    if (!st.ok())
                        return st;
                    registrations.push_back({handle, false});
                    readable_handles[trigger.id] = handle;
                } else {
                    auto handle =
                        loop->AddRepeating(trigger.interval, callback);
                    if (!handle.ok())
                        return handle.status();
                    registrations.push_back({*handle, true});
                }
            }
        }
        return Status::Ok();
    }
};

PipelineExecutor::PipelineExecutor(const std::string& name, size_t capacity,
                                   DropPolicy policy, double high, double low)
    : state_(std::make_shared<State>()) {
    state_->name = name;
    state_->capacity = std::max(size_t{1}, capacity);
    state_->policy = policy;
    state_->high = high;
    state_->low = low;
}
PipelineExecutor::~PipelineExecutor() {
    // 显式 Stop 的等待可超时重试；析构不能释放仍被 C++ 调用使用的对象，
    // 因而必须等到安全退出。不可取消的永久阻塞调用仍会使析构等待。
    Stop(std::chrono::milliseconds::max());
    state_->main->pool.reset();
    for (auto& lane : state_->sinks)
        lane->pool.reset();
}
const std::string& PipelineExecutor::name() const {
    return state_->name;
}
Status PipelineExecutor::BindCallbacks(
    const std::string& id, std::shared_ptr<ExecutorCallbacks> callbacks,
    uint32_t revision) {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (!callbacks || !callbacks->run || id.empty())
        return Error(StatusCode::kInvalidArgument,
                     "callbacks require id and run callback");
    if (s.started || s.main->bound)
        return Error(StatusCode::kConflict,
                     "executor binds exactly one callback set");
    auto endpoint = std::make_shared<Endpoint>();
    endpoint->callbacks = std::move(callbacks);
    Description d;
    d.output_types = endpoint->callbacks->output_types;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.main->binding = {id, endpoint, d, false, revision};
    s.main->bound = true;
    return Status::Ok();
}
Status PipelineExecutor::AddSink(const std::string& id,
                                 std::shared_ptr<Output> output,
                                 uint32_t revision) {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (!output || id.empty())
        return Error(StatusCode::kInvalidArgument,
                     "output requires id and resource");
    if (s.started)
        return Error(StatusCode::kConflict, "stop before adding outputs");
    for (const auto& lane : s.sinks)
        if (lane->binding.id == id || lane->binding.resource->output == output)
            return Error(StatusCode::kConflict, "duplicate output");
    auto endpoint = std::make_shared<Endpoint>();
    endpoint->output = std::move(output);
    Description d;
    d.input_types = endpoint->output->InputTypes();
    auto lane = std::make_shared<State::Lane>();
    lane->binding = {id, endpoint, d, false, revision};
    lane->bound = true;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.sinks.push_back(lane);
    return Status::Ok();
}
void PipelineExecutor::SetProcessPool(std::shared_ptr<ThreadPool> pool) {
    state_->configured_process = pool;
    state_->main->pool = std::move(pool);
}
void PipelineExecutor::SetSinkPool(std::shared_ptr<ThreadPool> pool) {
    state_->configured_sink = pool;
    for (auto& sink : state_->sinks)
        sink->pool = pool;
}
void PipelineExecutor::SetEventLoop(EventLoop* loop) {
    state_->loop = loop;
}
Status PipelineExecutor::Start() {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (s.started)
        return Error(StatusCode::kAlreadyExists, "pipeline already started");
    if (!s.main->bound || s.sinks.empty())
        return Error(StatusCode::kInvalidArgument,
                     "executor requires callbacks and outputs");
    // 在获取资源之前验证 Pipeline 最终输出类型；内部步骤由业务自己保证。
    auto check = [](const State::Binding& a, const State::Binding& b) {
        for (auto type : a.description.output_types)
            if (!Accepts(b.description, type))
                return false;
        return true;
    };
    for (auto& sink : s.sinks)
        if (!check(s.main->binding, sink->binding))
            return Error(StatusCode::kInvalidArgument,
                         "incompatible output data types");
    if (!s.main->pool) {
        s.main->pool = s.configured_process.lock();
        if (!s.main->pool)
            s.main->pool = Fallback(false);
    }
    for (auto& sink : s.sinks)
        if (!sink->pool) {
            sink->pool = s.configured_sink.lock();
            if (!sink->pool)
                sink->pool = Fallback(true);
        }
    std::vector<State::Binding*> order;
    for (auto& sink : s.sinks)
        order.push_back(&sink->binding);
    order.push_back(&s.main->binding);
    auto rollback = [&]() -> Status {
        Status cleanup;
        for (auto i = order.rbegin(); i != order.rend(); ++i) {
            if (!(*i)->started)
                continue;
            auto st = Call([&] { return (*i)->resource->Stop(); });
            if (st.ok())
                (*i)->started = false;
            else
                cleanup = st;
        }
        if (!cleanup.ok()) {
            // 资源关闭失败不能假装已停止；保留全部所有权供 Stop 再次清理。
            std::lock_guard<std::mutex> lock(s.mutex);
            s.started = s.stopping = s.failed = s.end_sent = true;
            s.accepting = false;
            s.stats.lifecycle = "stopping";
            ++s.stats.errors;
            s.stats.completion = "incomplete";
            s.stats.last_error = cleanup.ToString();
        }
        return cleanup;
    };
    for (auto* binding : order) {
        auto status = Call([&] { return binding->resource->CheckSupport(); });
        if (status.ok()) {
            // Start 失败也可能已创建部分资源，需尝试 Stop 并允许清理失败重试。
            binding->started = true;
            status = Call([&] { return binding->resource->Start(); });
        }
        if (!status.ok()) {
            rollback();
            return status;
        }
    }
    Status trigger_status = Call([&] {
        std::set<std::pair<PipelineEventKind, uint64_t>> unique;
        for (const auto& trigger : s.main->binding.resource->Triggers()) {
            if ((trigger.event != PipelineEventKind::kTimer &&
                 trigger.event != PipelineEventKind::kFlush &&
                 trigger.event != PipelineEventKind::kReadable) ||
                !unique.insert({trigger.event, trigger.id}).second ||
                (trigger.event == PipelineEventKind::kReadable
                     ? trigger.fd < 0
                     : trigger.interval.count() <= 0))
                return Error(StatusCode::kInvalidArgument,
                             "invalid or duplicate callbacks trigger");
        }
        return Status::Ok();
    });
    if (!trigger_status.ok()) {
        rollback();
        return trigger_status;
    }
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.failed = s.stopping = s.paused = s.end_sent = false;
        s.accepting = s.started = true;
        ++s.generation;
        s.stats = ExecutionSnapshot{};
        s.stats.lifecycle = "running";
        s.stats.session_id = next_session++;
        s.stats.started_ns = NowNs();
        s.stats.completion = "active";
        s.next_sequence = 1;
        s.main->closed = false;
        for (auto& sink : s.sinks)
            sink->closed = false;
    }
    auto status = Call([&] { return s.Register(); });
    if (!status.ok()) {
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.accepting = false;
            ++s.generation;
        }
        s.Unregister();
        if (!s.Wait(std::chrono::steady_clock::now() + std::chrono::seconds(5)))
            return Error(StatusCode::kUnavailable,
                         "start rollback still draining");
        auto cleanup = rollback();
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (cleanup.ok())
                s.started = false;
            s.stats.lifecycle = cleanup.ok() ? "stopped" : "stopping";
            s.stats.completion = "incomplete";
            s.stats.stopped_ns = NowNs();
            ++s.stats.errors;
            s.stats.last_error = status.ToString();
        }
    }
    return status;
}
Status PipelineExecutor::Enqueue(DataBatchPtr batch) {
    return Trigger("", PipelineEvent::Data(std::move(batch)));
}
Status PipelineExecutor::InjectFlush() {
    return Trigger("", PipelineEvent::Signal(PipelineEventKind::kFlush));
}
Status PipelineExecutor::Trigger(const std::string& id, PipelineEvent event) {
    auto& s = *state_;
    uint64_t version;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        version = s.generation;
        if (!id.empty() && (!s.main->bound || id != s.main->binding.id))
            return Error(StatusCode::kNotFound, "unknown callbacks " + id);
    }
    return s.Post(std::move(event), version);
}

bool PipelineExecutor::WaitIdle(std::chrono::milliseconds timeout) {
    return state_->Wait(std::chrono::steady_clock::now() + timeout);
}
bool PipelineExecutor::IsRunning() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->accepting;
}
Status PipelineExecutor::Pause() {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (!s.started || s.stopping)
        return Error(StatusCode::kConflict, "pipeline not running");
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.accepting = false;
        ++s.generation;
        s.stats.lifecycle = "pausing";
    }
    auto status = s.Unregister();
    if (!status.ok())
        return status;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    if (!s.WaitMain(deadline))
        return Error(StatusCode::kUnavailable,
                     "pause timed out; resources retained");
    {
        auto& n = s.main->binding;
        status = Call([&] { return n.resource->Pause(); });
        if (!status.ok())
            return status;
    }
    if (!s.Wait(deadline))
        return Error(StatusCode::kUnavailable,
                     "output pause timed out; resources retained");
    for (auto& lane : s.sinks) {
        status = Call([&] { return lane->binding.resource->Pause(); });
        if (!status.ok())
            return status;
    }
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.paused = true;
        s.stats.lifecycle = "paused";
    }
    return Status::Ok();
}
Status PipelineExecutor::Resume() {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (!s.started || s.stopping || s.failed)
        return Error(StatusCode::kConflict, "pipeline cannot resume");
    if (!s.paused)
        return s.accepting
                   ? Status::Ok()
                   : Error(StatusCode::kConflict,
                           "pause is incomplete; retry Pause or Stop first");
    for (auto& lane : s.sinks) {
        auto st = Call([&] { return lane->binding.resource->Resume(); });
        if (!st.ok())
            return st;
    }
    {
        auto& n = s.main->binding;
        auto st = Call([&] { return n.resource->Resume(); });
        if (!st.ok())
            return st;
    }
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.accepting = true;
        ++s.generation;
    }
    auto status = Call([&] { return s.Register(); });
    if (!status.ok()) {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.FailLocked("resume", status);
        return status;
    }
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.paused = false;
        s.stats.lifecycle = "running";
    }
    return Status::Ok();
}
Status PipelineExecutor::Reconfigure(const std::string& id,
                                     const ConfigValue& config) {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (s.started && !s.paused)
        return Error(StatusCode::kConflict,
                     "pause pipeline before reconfiguration");
    State::Binding* target = nullptr;
    if (s.main->bound && s.main->binding.id == id)
        target = &s.main->binding;
    if (!target)
        return Error(StatusCode::kNotFound, "unknown instance " + id);
    // 先用旧配置关闭业务窗口并刷新输出，防止同一窗口混入两套配置。
    if (s.started) {
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            auto st = s.PushLocked(
                s.main, {PipelineEvent::Signal(PipelineEventKind::kFlush)},
                true);
            if (!st.ok())
                return st;
        }
        if (!s.Wait(std::chrono::steady_clock::now() + std::chrono::seconds(5)))
            return Error(StatusCode::kUnavailable,
                         "reconfiguration flush timed out");
    }
    auto status = Call([&] { return target->resource->Reconfigure(config); });
    if (status.ok()) {
        std::lock_guard<std::mutex> lock(s.mutex);
        target->description.output_types =
            target->resource->callbacks->output_types;
        ++target->revision;
    }
    return status;
}
Status PipelineExecutor::Stop(std::chrono::milliseconds timeout) {
    auto& s = *state_;
    std::lock_guard<std::mutex> control(s.lifecycle_mutex);
    if (!s.started)
        return Status::Ok();
    const auto deadline = timeout == std::chrono::milliseconds::max()
                              ? std::chrono::steady_clock::time_point::max()
                              : std::chrono::steady_clock::now() + timeout;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        s.accepting = false;
        s.stopping = true;
        ++s.generation;
        s.stats.lifecycle = "stopping";
    }
    auto status = s.Unregister();
    if (!status.ok())
        return status;
    if (!s.WaitMain(deadline))
        return Error(StatusCode::kUnavailable,
                     "stop timed out; in-flight resources retained");
    // 主流程及其续跑全部返回后才能静默生产资源，不能并发关闭采样句柄。
    {
        auto& n = s.main->binding;
        auto st = n.started ? Call([&] { return n.resource->Pause(); })
                            : Status::Ok();
        if (!st.ok())
            return st;
    }
    if (!s.end_sent) {
        std::lock_guard<std::mutex> lock(s.mutex);
        auto st = s.PushLocked(
            s.main, {PipelineEvent::Signal(PipelineEventKind::kEndInput)},
            true);
        if (!st.ok())
            return st;
        s.end_sent = true;
    }
    if (!s.Wait(deadline))
        return Error(StatusCode::kUnavailable,
                     "output drain timed out; resources retained");
    Status cleanup;
    {
        auto& n = s.main->binding;
        if (n.started) {
            auto st = Call([&] { return n.resource->Stop(); });
            if (!st.ok())
                cleanup = st;
            else
                n.started = false;
        }
    }
    for (auto& sink : s.sinks)
        if (sink->binding.started) {
            auto st = Call([&] { return sink->binding.resource->Stop(); });
            if (!st.ok())
                cleanup = st;
            else
                sink->binding.started = false;
        }
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!cleanup.ok()) {
            s.stats.lifecycle = "stopping";
            ++s.stats.errors;
            s.stats.last_error = cleanup.message();
            return cleanup;
        }
        s.started = false;
        s.stats.stopped_ns = NowNs();
        s.stats.completion =
            s.stats.errors || s.stats.dropped || s.stats.output_dropped
                ? "incomplete"
                : "complete";
        s.stats.lifecycle = s.failed ? "failed" : "stopped";
    }
    // 执行器最后一个强引用在管理/调用线程释放；不能让 worker 持有的最后
    // 一份 State 触发线程池析构，否则可能 join 当前线程。
    s.main->pool.reset();
    for (auto& sink : s.sinks)
        sink->pool.reset();
    return cleanup;
}
Status PipelineExecutor::RemoveSinkRuntime(const std::string& id,
                                           bool* removed) {
    if (removed)
        *removed = false;
    bool resume;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        resume = state_->accepting;
    }
    if (resume) {
        auto st = Pause();
        if (!st.ok())
            return st;
    }
    Status result;
    {
        std::lock_guard<std::mutex> control(state_->lifecycle_mutex);
        std::shared_ptr<State::Lane> lane;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            auto it = std::find_if(
                state_->sinks.begin(), state_->sinks.end(),
                [&](const auto& p) { return p->binding.id == id; });
            if (it == state_->sinks.end())
                return Error(StatusCode::kNotFound, "unknown output " + id);
            lane = *it;
        }
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (!state_->IdleLocked())
                return Error(StatusCode::kConflict, "pipeline still draining");
        }
        if (lane->binding.started) {
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                result = state_->PushLocked(
                    lane, {PipelineEvent::Signal(PipelineEventKind::kEndInput)},
                    true);
            }
            if (!result.ok())
                return result;
            if (!state_->Wait(std::chrono::steady_clock::now() +
                              std::chrono::seconds(5)))
                return Error(StatusCode::kUnavailable,
                             "output removal timed out");
            result = Call([&] { return lane->binding.resource->Stop(); });
            if (!result.ok())
                return result;
            lane->binding.started = false;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        lane->closed = true;
        state_->sinks.erase(
            std::remove(state_->sinks.begin(), state_->sinks.end(), lane),
            state_->sinks.end());
        if (removed)
            *removed = true;
    }
    if (resume && !state_->sinks.empty())
        return Resume();
    return result;
}
ExecutionSnapshot PipelineExecutor::GetSnapshot() const {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    auto snap = s.stats;
    snap.queued_items = s.main->queue.size() + s.main->current.size();
    snap.input_pressure = s.main->pressure;
    snap.queued_bytes = s.main->bytes;
    for (const auto& w : s.main->current)
        snap.queued_bytes += w.cost();
    for (const auto& sink : s.sinks) {
        snap.output_pressure |= sink->pressure;
        snap.output_items += sink->queue.size() + sink->current.size();
        snap.output_bytes += sink->bytes;
    }
    snap.scheduling =
        s.main->waiting ? "waiting"
        : s.main->scheduled
            ? (s.stats.current_phase.empty() ? "ready" : "running")
            : "idle";
    return snap;
}
}  // namespace illuminator::detail

namespace illuminator::detail {
bool PipelineExecutor::HasActiveResources() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->started;
}
}  // namespace illuminator::detail
