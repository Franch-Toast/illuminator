#pragma once
#include "src/core/scheduler.h"
#include "src/core/thread_pool.h"
#include "src/core/watchdog.h"
#include <atomic>
#include <functional>
namespace illuminator::runtime {
class SchedulerRunner {
   public:
    SchedulerRunner(core::Scheduler&, core::ThreadPool&, core::ThreadPool&,
                    core::Watchdog&);
    ~SchedulerRunner();
    void start();
    void stop();
    // Exposed for deterministic Submit rejection tests.
    bool dispatch_one();
    std::atomic<uint64_t> dropped_tasks{0};
    std::function<uint64_t(uint32_t)> capabilities;

   private:
    struct Work;
    static void execute(void*);
    core::Scheduler& scheduler_;
    core::ThreadPool& compute_;
    core::ThreadPool& blocking_;
    core::Watchdog& watchdog_;
    std::atomic<bool> stopped_{false};
    std::thread runner_;
};
}  // namespace illuminator::runtime
