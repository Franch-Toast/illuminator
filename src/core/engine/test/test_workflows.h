#pragma once
#include <condition_variable>
#include <functional>
#include <mutex>
#include <vector>
#include "core/engine/pipeline.h"
namespace illuminator::test {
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
struct TestEvent : WorkflowEvent {
    TestEvent(const WorkflowEvent& e) : WorkflowEvent(e) {}
    ConstDataBatchPtr published;
    ConstDataBatchPtr Data() const { return published ? published : batch; }
    static TestEvent ReadOnly(ConstDataBatchPtr b) {
        TestEvent e(WorkflowEvent::Signal(WorkflowEventKind::kData));
        e.published = std::move(b);
        return e;
    }
};
// 单个测试对象同时提供工作流与输出适配器，只用于复用并发故障注入代码。
class Node : public Workflow, public illuminator::Output {
   public:
    using Fn = std::function<Status(const TestEvent&, WorkflowOutput&)>;
    explicit Node(Fn fn = {}, bool terminal = false)
        : fn(std::move(fn)), terminal(terminal) {
        name = "test_workflow";
        run = [this](const WorkflowEvent& e, WorkflowProgress& p,
                     WorkflowOutput& o) {
            return continuation ? continuation(e, p, o)
                                : Execute(TestEvent(e), o);
        };
        Workflow::triggers = [this] { return triggers; };
        Workflow::start = [this] { return Start(); };
        Workflow::stop = [this] { return Stop(); };
        Workflow::pause = [this] { return Pause(); };
        Workflow::resume = [this] { return Resume(); };
        Workflow::reconfigure = [this](const ConfigValue& c) {
            return reconfigure ? reconfigure(c) : Status::Ok();
        };
    }
    const char* Name() const override { return "test_output"; }
    const char* Version() const override { return "3"; }
    Status Execute(const TestEvent& e, WorkflowOutput& out) {
        if (fn)
            return fn(e, out);
        if (e.kind == WorkflowEventKind::kData && !terminal)
            return out.Emit(e.MutableData());
        return Status::Ok();
    }
    Status Write(ConstDataBatchPtr b) override {
        WorkflowOutput o;
        return Execute(TestEvent::ReadOnly(std::move(b)), o);
    }
    Status Flush() override {
        WorkflowOutput o;
        return Execute(
            TestEvent(WorkflowEvent::Signal(WorkflowEventKind::kFlush)), o);
    }
    Status Start() override { return start ? start() : Status::Ok(); }
    Status Stop() override {
        WorkflowOutput o;
        auto s = terminal ? Execute(TestEvent(WorkflowEvent::Signal(
                                        WorkflowEventKind::kEndInput)),
                                    o)
                          : Status::Ok();
        return s.ok() && stop ? stop() : s;
    }
    Status Pause() override { return pause ? pause() : Status::Ok(); }
    Status Resume() override { return resume ? resume() : Status::Ok(); }
    Fn fn;
    bool terminal;
    std::vector<WorkflowTrigger> triggers;
    std::function<Status()> start, stop, pause, resume;
    std::function<Status(const ConfigValue&)> reconfigure;
    std::function<Status(const WorkflowEvent&, WorkflowProgress&,
                         WorkflowOutput&)>
        continuation;
};
struct CapturedOutput {
    std::mutex mutex;
    std::vector<uint64_t> sequence;
    bool read_only = true;
    size_t flushes = 0, ends = 0;
    std::shared_ptr<Node> Sink() {
        return std::make_shared<Node>(
            [this](const TestEvent& e, WorkflowOutput&) {
                std::lock_guard<std::mutex> lock(mutex);
                if (e.kind == WorkflowEventKind::kData) {
                    read_only &= !e.MutableData();
                    sequence.push_back(e.Data()->sequence());
                }
                if (e.kind == WorkflowEventKind::kFlush)
                    ++flushes;
                if (e.kind == WorkflowEventKind::kEndInput)
                    ++ends;
                return Status::Ok();
            },
            true);
    }
};
inline void Assemble(Pipeline& p, std::shared_ptr<Workflow> step,
                     std::shared_ptr<illuminator::Output> sink) {
    if (!p.BindWorkflow("input", step).ok() || !p.AddSink("out", sink).ok())
        throw std::runtime_error("test assembly failed");
}
}  // namespace illuminator::test
