// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <vector>
#include "core/engine/detail/pipeline_executor.h"
namespace illuminator::test {
using detail::PipelineExecutor;
using namespace std::chrono_literals;
inline DataBatchPtr Batch(uint64_t sequence = 1) {
    auto batch = std::make_shared<DataBatch>(DataBatch::Type::kMetrics);
    batch->SetSequence(sequence);
    batch->AddRecord();
    return batch;
}
class Gate {
   public:
    void Enter() {
        std::unique_lock<std::mutex> lock(mutex_);
        entered_ = true;
        cv_.notify_all();
        cv_.wait(lock, [&] { return open_; });
    }
    bool Wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, 2s, [&] { return entered_; });
    }
    void Open() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = true;
        cv_.notify_all();
    }

   private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool entered_ = false, open_ = false;
};
// 测试事件可包装输出端只读视图；生产工作流无需了解输出执行协议。
struct TestEvent : PipelineEvent {
    TestEvent(const PipelineEvent& e) : PipelineEvent(e) {}
    ConstDataBatchPtr published;
    ConstDataBatchPtr Data() const { return published ? published : batch; }
    static TestEvent ReadOnly(ConstDataBatchPtr b) {
        TestEvent e(PipelineEvent::Signal(PipelineEventKind::kData));
        e.published = std::move(b);
        return e;
    }
};
// 单个测试对象同时提供工作流与输出适配器，只用于复用并发故障注入代码。
class Node : public detail::ExecutorCallbacks, public illuminator::Output {
   public:
    using Fn = std::function<Status(const TestEvent&, PipelineOutput&)>;
    explicit Node(Fn fn = {}, bool terminal = false)
        : fn(std::move(fn)), terminal(terminal) {
        name = "test_workflow";
        run = [this](const PipelineEvent& e, PipelineProgress& p,
                     PipelineOutput& o) {
            return continuation ? continuation(e, p, o)
                                : Execute(TestEvent(e), o);
        };
        detail::ExecutorCallbacks::triggers = [this] { return triggers; };
        detail::ExecutorCallbacks::start = [this] { return Start(); };
        detail::ExecutorCallbacks::stop = [this] { return Stop(); };
        detail::ExecutorCallbacks::pause = [this] { return Pause(); };
        detail::ExecutorCallbacks::resume = [this] { return Resume(); };
        detail::ExecutorCallbacks::reconfigure = [this](const ConfigValue& c) {
            return reconfigure ? reconfigure(c) : Status::Ok();
        };
    }
    const char* Name() const override { return "test_output"; }
    const char* Version() const override { return "3"; }
    Status Execute(const TestEvent& e, PipelineOutput& out) {
        if (fn)
            return fn(e, out);
        if (e.kind == PipelineEventKind::kData && !terminal)
            return out.Emit(e.MutableData());
        return Status::Ok();
    }
    Status Write(ConstDataBatchPtr b) override {
        PipelineOutput o;
        return Execute(TestEvent::ReadOnly(std::move(b)), o);
    }
    Status Flush() override {
        PipelineOutput o;
        return Execute(
            TestEvent(PipelineEvent::Signal(PipelineEventKind::kFlush)), o);
    }
    Status Start() override { return start ? start() : Status::Ok(); }
    Status Stop() override {
        PipelineOutput o;
        auto s = terminal ? Execute(TestEvent(PipelineEvent::Signal(
                                        PipelineEventKind::kEndInput)),
                                    o)
                          : Status::Ok();
        return s.ok() && stop ? stop() : s;
    }
    Status Pause() override { return pause ? pause() : Status::Ok(); }
    Status Resume() override { return resume ? resume() : Status::Ok(); }
    Fn fn;
    bool terminal;
    std::vector<PipelineTrigger> triggers;
    std::function<Status()> start, stop, pause, resume;
    std::function<Status(const ConfigValue&)> reconfigure;
    std::function<Status(const PipelineEvent&, PipelineProgress&,
                         PipelineOutput&)>
        continuation;
};
struct CapturedOutput {
    std::mutex mutex;
    std::vector<uint64_t> sequence;
    bool read_only = true;
    size_t flushes = 0, ends = 0;
    std::shared_ptr<Node> Sink() {
        return std::make_shared<Node>(
            [this](const TestEvent& e, PipelineOutput&) {
                std::lock_guard<std::mutex> lock(mutex);
                if (e.kind == PipelineEventKind::kData) {
                    read_only &= !e.MutableData();
                    sequence.push_back(e.Data()->sequence());
                }
                if (e.kind == PipelineEventKind::kFlush)
                    ++flushes;
                if (e.kind == PipelineEventKind::kEndInput)
                    ++ends;
                return Status::Ok();
            },
            true);
    }
};
inline void Assemble(PipelineExecutor& p,
                     std::shared_ptr<detail::ExecutorCallbacks> step,
                     std::shared_ptr<illuminator::Output> sink) {
    if (!p.BindCallbacks("input", step).ok() || !p.AddSink("out", sink).ok())
        throw std::runtime_error("test assembly failed");
}
}  // namespace illuminator::test
