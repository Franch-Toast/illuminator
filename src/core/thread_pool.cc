#include "src/core/thread_pool.h"

#include "src/abi/il_plugin.h"

namespace illuminator::core {

ThreadPool::ThreadPool(size_t thread_count, size_t queue_capacity,
                       PoolKind kind)
    : queue_(queue_capacity), thread_count_(thread_count), kind_(kind) {
    workers_.reserve(thread_count);
}

ThreadPool::~ThreadPool() {
    Stop();
}

Status ThreadPool::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_)
        return Status::Error(StatusCode::kState, "thread pool already started");
    if (thread_count_ == 0 || queue_.empty()) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "thread pool dimensions must be positive");
    }
    started_ = true;
    stopping_ = false;
    for (size_t index = 0; index < thread_count_; ++index) {
        workers_.emplace_back(&ThreadPool::WorkerLoop, this);
    }
    return Status::Ok();
}

Status ThreadPool::Submit(PoolTask task) noexcept {
    if (task.callback == nullptr) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task callback is null");
    }
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return Status::Error(StatusCode::kBackpressure,
                             "thread pool queue is contended");
    }
    if (!started_ || stopping_) {
        return Status::Error(StatusCode::kState,
                             "thread pool is not accepting work");
    }
    if (count_ == queue_.size()) {
        return Status::Error(StatusCode::kBackpressure,
                             "thread pool queue is full");
    }
    queue_[(head_ + count_) % queue_.size()] = task;
    ++count_;
    ready_.notify_one();
    return Status::Ok();
}

void ThreadPool::Stop() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_)
            return;
        stopping_ = true;
    }
    ready_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable())
            worker.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    workers_.clear();
    started_ = false;
}

void ThreadPool::WorkerLoop() noexcept {
    for (;;) {
        PoolTask task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || count_ != 0; });
            if (count_ == 0 && stopping_)
                return;
            task = queue_[head_];
            queue_[head_] = PoolTask{};
            head_ = (head_ + 1) % queue_.size();
            --count_;
        }
        task.callback(task.context);
    }
}

PoolKind PoolForCapabilities(uint64_t capabilities) noexcept {
    return (capabilities & IL_CAP_BLOCKING_STEP) ? PoolKind::kBlocking
                                                 : PoolKind::kCompute;
}

Status RouteStep(uint64_t capabilities, PoolTask task, ThreadPool& compute,
                 ThreadPool& blocking) noexcept {
    if (compute.kind() != PoolKind::kCompute ||
        blocking.kind() != PoolKind::kBlocking)
        return Status::Error(StatusCode::kInvalidArgument,
                             "incorrect pool roles");
    return PoolForCapabilities(capabilities) == PoolKind::kBlocking
               ? blocking.Submit(task)
               : compute.Submit(task);
}

}  // namespace illuminator::core
