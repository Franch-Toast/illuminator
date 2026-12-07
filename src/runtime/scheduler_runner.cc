#include "src/runtime/scheduler_runner.h"
#include "src/control/json_util.h"
#include <chrono>
namespace illuminator::runtime {
struct SchedulerRunner::Work {
    SchedulerRunner* owner;
    core::ScheduledWork work;
};
SchedulerRunner::SchedulerRunner(core::Scheduler& s, core::ThreadPool& c,
                                 core::ThreadPool& b, core::Watchdog& w)
    : scheduler_(s), compute_(c), blocking_(b), watchdog_(w) {}
SchedulerRunner::~SchedulerRunner() {
    stop();
}
void SchedulerRunner::execute(void* ptr) {
    std::unique_ptr<Work> w(static_cast<Work*>(ptr));
    auto& self = *w->owner;
    const auto begin = control::steady_ns();
    auto started = self.watchdog_.StepStarted(w->work.instance_id, begin);
    (void)started;
    try {
        w->work.task.callback(w->work.task.context, w->work.budget);
    } catch (...) {
        ++self.dropped_tasks;
    }
    auto finished = self.watchdog_.StepFinished(w->work.instance_id);
    (void)finished;
    auto completed = self.scheduler_.Complete(
        w->work.instance,
        uint32_t(std::min<uint64_t>((control::steady_ns() - begin) / 1000,
                                    UINT32_MAX)),
        0);
    (void)completed;
}
// Note:.agents/notes/implemented/architecture/2026-11-26-adr-005-thread-lanes.md
bool SchedulerRunner::dispatch_one() {
    core::ScheduledWork work;
    if (!scheduler_.TryTake(&work))
        return false;
    auto context = std::make_unique<Work>(Work{this, work});
    auto status =
        core::RouteStep(capabilities ? capabilities(work.instance_id) : 0,
                        {execute, context.get()}, compute_, blocking_);
    // Submit is intentionally nonblocking and can reject a transient mutex
    // collision. Retry at most three times on this runner lane; a final
    // rejection still releases the scheduler in-flight gate and is counted.
    for (int retry = 0;
         !status.ok() && status.code() == core::StatusCode::kBackpressure &&
         retry < 3;
         ++retry) {
        std::this_thread::yield();
        status =
            core::RouteStep(capabilities ? capabilities(work.instance_id) : 0,
                            {execute, context.get()}, compute_, blocking_);
    }
    if (status.ok())
        context.release();
    else {
        auto complete = scheduler_.Complete(work.instance, 0, 0);
        (void)complete;
        ++dropped_tasks;
    }
    return true;
}
void SchedulerRunner::start() {
    stopped_ = false;
    runner_ = std::thread([this] {
        while (!stopped_) {
            if (!dispatch_one())
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
}
void SchedulerRunner::stop() {
    stopped_ = true;
    if (runner_.joinable())
        runner_.join();
}
}  // namespace illuminator::runtime
