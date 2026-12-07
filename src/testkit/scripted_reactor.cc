#include "src/testkit/scripted_reactor.h"

namespace illuminator::testkit {

core::Status ScriptedReactor::Watch(int fd, uint32_t mask,
                                    core::ReactorCallback callback,
                                    core::ReactorErrorCallback on_error,
                                    void* context) noexcept {
    if (fd < 0 || mask == 0 || callback == nullptr) {
        return core::Status::Error(core::StatusCode::kInvalidArgument,
                                   "invalid watch arguments");
    }
    WatchSlot* free_watch = nullptr;
    for (WatchSlot& watch : watches_) {
        if (watch.registered && watch.fd == fd) {
            return core::Status::Error(core::StatusCode::kState,
                                       "fd already watched");
        }
        if (!watch.registered && free_watch == nullptr)
            free_watch = &watch;
    }
    if (free_watch == nullptr) {
        return core::Status::Error(core::StatusCode::kQuota,
                                   "watch capacity exceeded");
    }
    *free_watch = WatchSlot{fd, mask, callback, on_error, context, true, true};
    return core::Status::Ok();
}

core::Status ScriptedReactor::Rearm(int fd, uint32_t mask) noexcept {
    if (mask == 0) {
        return core::Status::Error(core::StatusCode::kInvalidArgument,
                                   "empty event mask");
    }
    for (WatchSlot& watch : watches_) {
        if (watch.registered && watch.fd == fd) {
            watch.mask = mask;
            watch.armed = true;
            return core::Status::Ok();
        }
    }
    return core::Status::Error(core::StatusCode::kInvalidArgument,
                               "fd is not watched");
}

core::Status ScriptedReactor::Unwatch(int fd) noexcept {
    for (WatchSlot& watch : watches_) {
        if (watch.registered && watch.fd == fd) {
            watch.registered = false;
            watch.armed = false;
            watch.fd = -1;
            return core::Status::Ok();
        }
    }
    return core::Status::Ok();
}

core::Status ScriptedReactor::Post(core::PostTask* task) noexcept {
    if (task == nullptr || task->callback_ == nullptr) {
        return core::Status::Error(core::StatusCode::kInvalidArgument,
                                   "invalid post task");
    }
    std::lock_guard<std::mutex> lock(posts_mutex_);
    if (post_count_ == posts_.size()) {
        return core::Status::Error(core::StatusCode::kBackpressure,
                                   "post queue is full");
    }
    bool expected = false;
    if (!task->queued_.compare_exchange_strong(expected, true,
                                               std::memory_order_acq_rel)) {
        return core::Status::Error(core::StatusCode::kState,
                                   "post task is already queued");
    }
    posts_[(post_head_ + post_count_) % posts_.size()] = task;
    ++post_count_;
    return core::Status::Ok();
}

core::Status ScriptedReactor::Run() noexcept {
    if (stopped_.load(std::memory_order_acquire))
        return core::Status::Ok();
    DrainPosted();
    return core::Status::Ok();
}

core::Status ScriptedReactor::Fire(int fd, uint32_t events) noexcept {
    for (WatchSlot& watch : watches_) {
        if (!watch.registered || !watch.armed || watch.fd != fd)
            continue;
        if ((events & (core::kErrorEvent | core::kHangup)) != 0) {
            const core::ReactorErrorCallback on_error = watch.on_error;
            void* context = watch.context;
            watch.registered = false;
            watch.armed = false;
            watch.fd = -1;
            if (on_error != nullptr)
                on_error(context, core::StatusCode::kIo);
            return core::Status::Ok();
        }
        watch.armed = false;
        watch.callback(watch.context, events & watch.mask);
        return core::Status::Ok();
    }
    return core::Status::Error(core::StatusCode::kInvalidArgument,
                               "fd is not armed");
}

void ScriptedReactor::DrainPosted() noexcept {
    for (;;) {
        core::PostTask* task = nullptr;
        {
            std::lock_guard<std::mutex> lock(posts_mutex_);
            if (post_count_ == 0)
                return;
            task = posts_[post_head_];
            posts_[post_head_] = nullptr;
            post_head_ = (post_head_ + 1) % posts_.size();
            --post_count_;
        }
        task->queued_.store(false, std::memory_order_release);
        task->callback_(task->context_, 0);
    }
}

}  // namespace illuminator::testkit
