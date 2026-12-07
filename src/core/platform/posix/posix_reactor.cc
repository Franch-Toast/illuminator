#include "src/core/platform/posix/posix_reactor.h"

#include <errno.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

namespace illuminator::core::platform::posix {

PosixReactor::PosixReactor() noexcept
    : post_head_(&stub_), post_tail_(&stub_) {}

PosixReactor::~PosixReactor() {
    if (event_fd_ >= 0)
        close(event_fd_);
    if (epoll_fd_ >= 0)
        close(epoll_fd_);
}

Status PosixReactor::Init() noexcept {
    if (epoll_fd_ >= 0)
        return Status::Error(StatusCode::kState, "reactor already initialized");
    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0)
        return Status::Error(StatusCode::kIo, "epoll_create1 failed");
    event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (event_fd_ < 0)
        return Status::Error(StatusCode::kIo, "eventfd failed");

    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = 0;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, event_fd_, &event) != 0) {
        return Status::Error(StatusCode::kIo, "failed to register eventfd");
    }
    return Status::Ok();
}

Status PosixReactor::Watch(int fd, uint32_t mask, ReactorCallback callback,
                           ReactorErrorCallback on_error,
                           void* context) noexcept {
    if (epoll_fd_ < 0 || fd < 0 || callback == nullptr || mask == 0) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid watch arguments");
    }
    WatchSlot* free_slot = nullptr;
    for (WatchSlot& slot : watches_) {
        if (slot.active && slot.fd == fd) {
            return Status::Error(StatusCode::kState, "fd already watched");
        }
        if (!slot.active && free_slot == nullptr)
            free_slot = &slot;
    }
    if (free_slot == nullptr)
        return Status::Error(StatusCode::kQuota, "watch capacity exceeded");
    free_slot->fd = fd;
    free_slot->mask = mask;
    free_slot->callback = callback;
    free_slot->on_error = on_error;
    free_slot->context = context;
    free_slot->active = true;
    return UpdateWatch(*free_slot, mask, EPOLL_CTL_ADD);
}

Status PosixReactor::Rearm(int fd, uint32_t mask) noexcept {
    if (mask == 0)
        return Status::Error(StatusCode::kInvalidArgument, "empty event mask");
    for (WatchSlot& slot : watches_) {
        if (slot.active && slot.fd == fd) {
            slot.mask = mask;
            return UpdateWatch(slot, mask, EPOLL_CTL_MOD);
        }
    }
    return Status::Error(StatusCode::kInvalidArgument, "fd is not watched");
}

Status PosixReactor::Unwatch(int fd) noexcept {
    for (WatchSlot& slot : watches_) {
        if (!slot.active || slot.fd != fd)
            continue;
        const int result = epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        slot.active = false;
        slot.fd = -1;
        if (result != 0 && errno != ENOENT && errno != EBADF) {
            return Status::Error(StatusCode::kIo, "epoll_ctl delete failed");
        }
        return Status::Ok();
    }
    return Status::Ok();
}

Status PosixReactor::Post(PostTask* task) noexcept {
    if (task == nullptr || task->callback_ == nullptr ||
        stopped_.load(std::memory_order_acquire)) {
        return Status::Error(StatusCode::kInvalidArgument, "invalid post task");
    }
    bool expected = false;
    if (!task->queued_.compare_exchange_strong(expected, true,
                                               std::memory_order_acq_rel)) {
        return Status::Error(StatusCode::kState, "post task is already queued");
    }
    task->next_.store(nullptr, std::memory_order_relaxed);
    PostTask* previous = post_head_.exchange(task, std::memory_order_acq_rel);
    previous->next_.store(task, std::memory_order_release);
    return Wake();
}

uint64_t PosixReactor::NowNs() const noexcept {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        return 0;
    return static_cast<uint64_t>(value.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(value.tv_nsec);
}

Status PosixReactor::Run() noexcept {
    if (epoll_fd_ < 0)
        return Status::Error(StatusCode::kState, "reactor is not initialized");
    std::array<epoll_event, 64> events{};
    while (!stopped_.load(std::memory_order_acquire)) {
        const int count = epoll_wait(epoll_fd_, events.data(),
                                     static_cast<int>(events.size()), -1);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            return Status::Error(StatusCode::kIo, "epoll_wait failed");
        for (int index = 0; index < count; ++index) {
            Dispatch(events[static_cast<size_t>(index)].data.u64,
                     events[static_cast<size_t>(index)].events);
        }
    }
    return Status::Ok();
}

void PosixReactor::Stop() noexcept {
    stopped_.store(true, std::memory_order_release);
    const Status status = Wake();
    (void)status;
}

Status PosixReactor::UpdateWatch(WatchSlot& slot, uint32_t mask,
                                 int operation) noexcept {
    epoll_event event{};
    if ((mask & kReadable) != 0)
        event.events |= EPOLLIN;
    if ((mask & kWritable) != 0)
        event.events |= EPOLLOUT;
    event.events |= EPOLLET | EPOLLONESHOT | EPOLLRDHUP;
    const size_t index = static_cast<size_t>(&slot - watches_.data());
    event.data.u64 = static_cast<uint64_t>(index + 1);
    if (epoll_ctl(epoll_fd_, operation, slot.fd, &event) != 0) {
        if (operation == EPOLL_CTL_ADD) {
            slot.active = false;
            slot.fd = -1;
        }
        return Status::Error(StatusCode::kIo, "epoll_ctl watch update failed");
    }
    return Status::Ok();
}

Status PosixReactor::Wake() noexcept {
    if (event_fd_ < 0)
        return Status::Error(StatusCode::kState, "reactor is not initialized");
    const uint64_t one = 1;
    for (;;) {
        const ssize_t bytes = write(event_fd_, &one, sizeof(one));
        if (bytes == static_cast<ssize_t>(sizeof(one)) ||
            (bytes < 0 && errno == EAGAIN)) {
            return Status::Ok();
        }
        if (bytes < 0 && errno == EINTR)
            continue;
        return Status::Error(StatusCode::kIo, "eventfd write failed");
    }
}

void PosixReactor::DrainWakeups() noexcept {
    uint64_t value = 0;
    while (read(event_fd_, &value, sizeof(value)) ==
           static_cast<ssize_t>(sizeof(value))) {
    }
    while (PostTask* task = PopPostTask()) {
        task->queued_.store(false, std::memory_order_release);
        task->callback_(task->context_, 0);
    }
}

PostTask* PosixReactor::PopPostTask() noexcept {
    PostTask* tail = post_tail_;
    PostTask* next = tail->next_.load(std::memory_order_acquire);
    if (tail == &stub_) {
        if (next == nullptr)
            return nullptr;
        post_tail_ = next;
        tail = next;
        next = tail->next_.load(std::memory_order_acquire);
    }
    if (next != nullptr) {
        post_tail_ = next;
        return tail;
    }
    if (tail != post_head_.load(std::memory_order_acquire))
        return nullptr;
    PushStub();
    next = tail->next_.load(std::memory_order_acquire);
    if (next != nullptr) {
        post_tail_ = next;
        return tail;
    }
    return nullptr;
}

void PosixReactor::PushStub() noexcept {
    stub_.next_.store(nullptr, std::memory_order_relaxed);
    PostTask* previous = post_head_.exchange(&stub_, std::memory_order_acq_rel);
    previous->next_.store(&stub_, std::memory_order_release);
}

void PosixReactor::Dispatch(uint64_t tag, uint32_t events) noexcept {
    if (tag == 0) {
        DrainWakeups();
        return;
    }
    const size_t index = static_cast<size_t>(tag - 1);
    if (index >= watches_.size())
        return;
    int fd = -1;
    ReactorCallback callback = nullptr;
    ReactorErrorCallback on_error = nullptr;
    void* context = nullptr;
    const WatchSlot& slot = watches_[index];
    if (!slot.active)
        return;
    fd = slot.fd;
    callback = slot.callback;
    on_error = slot.on_error;
    context = slot.context;
    if ((events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) != 0) {
        const Status status = Unwatch(fd);
        (void)status;
        if (on_error != nullptr)
            on_error(context, StatusCode::kIo);
        return;
    }
    uint32_t mask = 0;
    if ((events & EPOLLIN) != 0)
        mask |= kReadable;
    if ((events & EPOLLOUT) != 0)
        mask |= kWritable;
    if (callback != nullptr)
        callback(context, mask);
}

}  // namespace illuminator::core::platform::posix
