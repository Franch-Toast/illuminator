#ifndef ILLUMINATOR_SRC_CORE_THREAD_POOL_H_
#define ILLUMINATOR_SRC_CORE_THREAD_POOL_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "src/core/status.h"

namespace illuminator::core {

using PoolTaskCallback = void (*)(void* context);

enum class PoolKind : uint8_t { kCompute, kBlocking };

struct PoolTask {
    PoolTaskCallback callback = nullptr;
    void* context = nullptr;
};

class ThreadPool {
   public:
    ThreadPool(size_t thread_count, size_t queue_capacity,
               PoolKind kind = PoolKind::kCompute);
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ~ThreadPool();

    [[nodiscard]] Status Start();
    [[nodiscard]] Status Submit(PoolTask task) noexcept;
    void Stop() noexcept;
    size_t thread_count() const noexcept { return workers_.size(); }
    PoolKind kind() const noexcept { return kind_; }

   private:
    void WorkerLoop() noexcept;

    std::vector<PoolTask> queue_;
    std::vector<std::thread> workers_;
    size_t thread_count_;
    PoolKind kind_;
    size_t head_ = 0;
    size_t count_ = 0;
    bool started_ = false;
    bool stopping_ = false;
    std::mutex mutex_;
    std::condition_variable ready_;
};

// Runtime routing uses the ABI capability bit; a blocking task never falls
// back to compute when the blocking queue is full or stopped.
PoolKind PoolForCapabilities(uint64_t capabilities) noexcept;
[[nodiscard]] Status RouteStep(uint64_t capabilities, PoolTask task,
                               ThreadPool& compute,
                               ThreadPool& blocking) noexcept;

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_THREAD_POOL_H_
