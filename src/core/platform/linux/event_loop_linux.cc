// ============================================================================
// Linux EventLoop 实现 — epoll + eventfd + timerfd
// ============================================================================
//
// 线程模型：
//   - 一个专用事件线程执行 epoll_wait，分发 Watch 回调和定时器回调。
//   - Watch/Unwatch/AddTimer/CancelTimer/Post 可从任意线程调用；内部用
//     mutex 保护监听表、定时器堆和投递队列。
//   - eventfd 用于跨线程唤醒：Post 与 Stop 写入 eventfd，事件线程立即
//     返回 epoll_wait。
//   - timerfd 使用 CLOCK_MONOTONIC，每次按最小堆顶重新 arm；到期后读取
//     计数器并处理所有到期定时器。
//
// 回调约束：
//   - 回调在事件线程执行，必须快速返回，只做“通知/投递”，不得阻塞。
//   - Unwatch 会等待该句柄正在执行的回调结束；在回调内部撤销自身会返回
//     kWouldBlock（否则自等待死锁）。
//
// 生命周期：
//   - Stop 之后不再触发任何回调；Post 返回 kUnavailable。
//   - 析构自动调用 Stop 并关闭 epoll/timer/event fd。
// ============================================================================

#include "core/platform/linux/event_loop_linux.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <cerrno>

#include "core/common/logging.h"
#include "core/threading/thread_util.h"

namespace illuminator {
namespace {

thread_local const void* current_loop = nullptr;

constexpr uint64_t kInternalEventFd = 0;      // epoll data 标记：eventfd
constexpr uint64_t kInternalTimerFd = ~0ull;  // epoll data 标记：timerfd

uint32_t ToEpollEvents(EventBits bits) {
    uint32_t mask = 0;
    if (HasEvent(bits, EventBits::kReadable))
        mask |= EPOLLIN;
    if (HasEvent(bits, EventBits::kWritable))
        mask |= EPOLLOUT;
    // 对端关闭/错误总是需要通知，避免调用方永远等不到事件。
    mask |= EPOLLRDHUP;
    if (HasEvent(bits, EventBits::kOneShot))
        mask |= EPOLLONESHOT;
    return mask;
}

EventBits FromEpollEvents(uint32_t mask) {
    EventBits bits = EventBits::kNone;
    if (mask & EPOLLIN)
        bits |= EventBits::kReadable;
    if (mask & EPOLLOUT)
        bits |= EventBits::kWritable;
    if (mask & EPOLLERR)
        bits |= EventBits::kError;
    if (mask & (EPOLLHUP | EPOLLRDHUP))
        bits |= EventBits::kHangup;
    return bits;
}

class EventLoopLinux final : public EventLoop {
   public:
    EventLoopLinux() {
        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        event_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (epoll_fd_ < 0 || event_fd_ < 0 || timer_fd_ < 0) {
            IL_ERROR(
                "EventLoop: create fds failed (epoll={}, event={}, timer={})",
                epoll_fd_, event_fd_, timer_fd_);
            CloseFds();
            return;
        }

        struct epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = kInternalEventFd;
        epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, event_fd_, &ev);

        ev.events = EPOLLIN;
        ev.data.u64 = kInternalTimerFd;
        epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, timer_fd_, &ev);
    }

    ~EventLoopLinux() override {
        Stop();
        // 事件线程已退出；清空监听表后关闭 fd。
        {
            std::lock_guard<std::mutex> lock(watches_mutex_);
            watches_.clear();
        }
        CloseFds();
    }

    Status Start() override {
        if (current_loop == this)
            return Status::Error(StatusCode::kAlreadyExists,
                                 "EventLoop already on its event thread");
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (epoll_fd_ < 0) {
            return Status::Error(StatusCode::kUnavailable,
                                 "EventLoop fds not initialized");
        }
        if (thread_.joinable())
            return Status::Error(
                StatusCode::kAlreadyExists,
                "join the previous event thread before restart");
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true,
                                              std::memory_order_acq_rel)) {
            return Status::Error(StatusCode::kAlreadyExists,
                                 "EventLoop already running");
        }
        thread_ = std::thread([this] { Run(); });
        return Status::Ok();
    }

    Status Stop() override {
        if (current_loop == this) {
            running_.store(false, std::memory_order_release);
            // 在事件线程上调用 Stop：不能 join 自己。通知循环退出即可，
            // 析构/join 必须由其他线程完成。
            Wakeup();
            return Status::Error(StatusCode::kWouldBlock,
                                 "EventLoop::Stop called from loop thread");
        }
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        running_.store(false, std::memory_order_release);
        Wakeup();
        if (thread_.joinable())
            thread_.join();

        TimerHeap dropped_timers;
        {
            std::lock_guard<std::mutex> lock(timers_mutex_);
            timers_.swap(dropped_timers);
            cancelled_timers_.clear();
            active_timers_.clear();
            RearmTimerLocked();
        }

        // 丢弃未执行的投递，保证 Stop 返回后不再回调。
        std::deque<Callback> dropped;
        {
            std::lock_guard<std::mutex> lock(post_mutex_);
            dropped.swap(posted_);
        }
        dropped.clear();
        return Status::Ok();
    }

    bool IsRunning() const override {
        return running_.load(std::memory_order_acquire);
    }

    Status Watch(Handle* out_handle, int fd, EventBits events,
                 EventCallback callback) override {
        if (!out_handle || fd < 0 || !callback) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "EventLoop::Watch invalid argument");
        }

        auto state = std::make_shared<WatchState>();
        {
            std::lock_guard<std::mutex> lock(watches_mutex_);
            state->handle = next_watch_id_++;
            if (next_watch_id_ == 0)
                next_watch_id_ = 1;
            state->fd = fd;
            state->events = events;
            state->callback = std::move(callback);

            struct epoll_event ev{};
            ev.events = ToEpollEvents(events);
            ev.data.u64 = state->handle;
            if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
                return Status::Error(StatusCode::kInternal,
                                     std::string("epoll_ctl ADD failed: ") +
                                         std::strerror(errno));
            }
            watches_.emplace(state->handle, state);
            *out_handle = state->handle;
        }
        return Status::Ok();
    }

    Status Unwatch(Handle handle) override {
        std::shared_ptr<WatchState> state;
        {
            std::lock_guard<std::mutex> lock(watches_mutex_);
            auto it = watches_.find(handle);
            if (it == watches_.end()) {
                return Status::Error(StatusCode::kNotFound,
                                     "EventLoop::Unwatch unknown handle");
            }
            state = it->second;
            watches_.erase(it);
            epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, state->fd, nullptr);
        }

        // 先标记 inactive，确保尚未进入回调的 dispatch 直接放弃；
        // 再等待正在执行的回调结束。
        bool in_callback = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->active = false;
            in_callback = state->in_callback;
            if (in_callback && current_loop == this) {
                return Status::Error(StatusCode::kWouldBlock,
                                     "EventLoop::Unwatch called from its own "
                                     "callback");
            }
        }
        if (in_callback) {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&] { return !state->in_callback; });
        }
        return Status::Ok();
    }

    Status Rearm(Handle handle) override {
        std::lock_guard<std::mutex> lock(watches_mutex_);
        auto it = watches_.find(handle);
        if (it == watches_.end())
            return Status::Error(StatusCode::kNotFound,
                                 "watch no longer active");
        struct epoll_event ev{};
        ev.events = ToEpollEvents(it->second->events);
        ev.data.u64 = handle;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, it->second->fd, &ev) != 0)
            return Status::Error(StatusCode::kInternal, "epoll rearm failed");
        return Status::Ok();
    }

    StatusOr<Handle> AddTimer(std::chrono::nanoseconds delay,
                              Callback callback) override {
        return AddTimerEntry(delay, std::chrono::nanoseconds(0), false,
                             std::move(callback));
    }

    StatusOr<Handle> AddRepeating(std::chrono::nanoseconds interval,
                                  Callback callback) override {
        if (interval.count() <= 0) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "EventLoop::AddRepeating needs positive interval");
        }
        return AddTimerEntry(interval, interval, true, std::move(callback));
    }

    Status CancelTimer(Handle handle) override {
        std::lock_guard<std::recursive_mutex> callback_lock(
            timer_callback_mutex_);
        std::lock_guard<std::mutex> lock(timers_mutex_);
        if (handle == 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "EventLoop::CancelTimer invalid handle");
        }
        if (!active_timers_.count(handle))
            return Status::Ok();
        cancelled_timers_.insert(handle);
        RearmTimerLocked();
        return Status::Ok();
    }

    Status Post(Callback callback) override {
        if (!callback) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "EventLoop::Post empty callback");
        }
        if (!running_.load(std::memory_order_acquire)) {
            return Status::Error(StatusCode::kUnavailable,
                                 "EventLoop not running");
        }
        {
            std::lock_guard<std::mutex> lock(post_mutex_);
            if (!running_.load(std::memory_order_acquire))
                return Status::Error(StatusCode::kUnavailable,
                                     "EventLoop not running");
            posted_.push_back(std::move(callback));
        }
        Wakeup();
        return Status::Ok();
    }

   private:
    struct WatchState {
        Handle handle = 0;
        int fd = -1;
        EventBits events = EventBits::kNone;
        EventCallback callback;

        std::mutex mutex;
        std::condition_variable cv;
        bool active = true;
        bool in_callback = false;
    };

    struct TimerEntry {
        Handle id = 0;
        std::chrono::steady_clock::time_point next_fire;
        std::chrono::nanoseconds interval{0};
        bool repeating = false;
        Callback callback;
    };

    struct TimerCompare {
        bool operator()(const TimerEntry& a, const TimerEntry& b) const {
            return a.next_fire == b.next_fire
                       ? a.id > b.id
                       : a.next_fire > b.next_fire;  // 最小堆
        }
    };

    using TimerHeap =
        std::priority_queue<TimerEntry, std::vector<TimerEntry>, TimerCompare>;

    StatusOr<Handle> AddTimerEntry(std::chrono::nanoseconds delay,
                                   std::chrono::nanoseconds interval,
                                   bool repeating, Callback callback) {
        if (!callback) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "EventLoop::AddTimer empty callback");
        }
        if (delay.count() < 0) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "EventLoop::AddTimer negative delay");
        }
        std::lock_guard<std::mutex> lock(timers_mutex_);
        TimerEntry entry;
        entry.id = next_timer_id_++;
        if (next_timer_id_ == 0)
            next_timer_id_ = 1;
        const Handle assigned_id = entry.id;
        entry.next_fire = std::chrono::steady_clock::now() + delay;
        entry.interval = interval;
        entry.repeating = repeating;
        entry.callback = std::move(callback);
        timers_.push(std::move(entry));
        active_timers_.insert(assigned_id);
        RearmTimerLocked();
        return StatusOr<Handle>(assigned_id);
    }

    void Run() {
        SetThreadName("event-loop");
        current_loop = this;
        struct epoll_event events[32];

        while (running_.load(std::memory_order_acquire)) {
            int nfds = epoll_wait(epoll_fd_, events, 32, -1);
            if (nfds < 0) {
                if (errno == EINTR)
                    continue;
                IL_ERROR("EventLoop: epoll_wait failed: {}",
                         std::strerror(errno));
                break;
            }

            for (int i = 0; i < nfds; ++i) {
                const uint64_t token = events[i].data.u64;
                if (token == kInternalEventFd) {
                    DrainEventFd();
                    DrainPosted();
                } else if (token == kInternalTimerFd) {
                    DrainTimerFd();
                } else {
                    DispatchWatch(token, events[i].events);
                }
            }

            if (!running_.load(std::memory_order_acquire))
                break;

            // 处理本轮新增/到期的定时器；Post 的 eventfd 会在下一轮唤醒。
            ProcessTimers();
            DrainPosted();
        }

        // 循环退出后不再执行任何用户回调。
        std::deque<Callback> dropped;
        {
            std::lock_guard<std::mutex> lock(post_mutex_);
            dropped.swap(posted_);
        }
        dropped.clear();
    }

    void DispatchWatch(uint64_t handle, uint32_t raw_events) {
        std::shared_ptr<WatchState> state;
        {
            std::lock_guard<std::mutex> lock(watches_mutex_);
            auto it = watches_.find(handle);
            if (it == watches_.end())
                return;  // 已 Unwatch，忽略陈旧事件
            state = it->second;
        }

        EventCallback callback;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (!state->active)
                return;
            state->in_callback = true;
            callback = state->callback;
        }

        try {
            callback(FromEpollEvents(raw_events));
        } catch (...) {
            IL_ERROR("EventLoop: watch callback threw");
        }

        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->in_callback = false;
            state->cv.notify_all();
        }
    }

    void ProcessTimers() {
        std::vector<TimerEntry> fired;
        {
            std::lock_guard<std::mutex> lock(timers_mutex_);
            PurgeCancelledLocked();
            auto now = std::chrono::steady_clock::now();
            while (!timers_.empty() && timers_.top().next_fire <= now) {
                fired.push_back(timers_.top());
                timers_.pop();
            }
        }

        for (auto& entry : fired) {
            std::lock_guard<std::recursive_mutex> callback_lock(
                timer_callback_mutex_);
            if (!running_.load(std::memory_order_acquire))
                break;

            bool cancelled = false;
            {
                std::lock_guard<std::mutex> lock(timers_mutex_);
                cancelled = cancelled_timers_.count(entry.id) != 0;
            }
            if (cancelled) {
                std::lock_guard<std::mutex> lock(timers_mutex_);
                cancelled_timers_.erase(entry.id);
                active_timers_.erase(entry.id);
                continue;
            }

            try {
                entry.callback();
            } catch (...) {
                // 回调异常不能终止事件线程。
                IL_ERROR("EventLoop: timer callback threw");
            }

            if (!entry.repeating || !running_.load(std::memory_order_acquire)) {
                // 一次性定时器已完成，清掉可能残留的取消标记。
                std::lock_guard<std::mutex> lock(timers_mutex_);
                cancelled_timers_.erase(entry.id);
                active_timers_.erase(entry.id);
                continue;
            }

            std::lock_guard<std::mutex> lock(timers_mutex_);
            if (cancelled_timers_.count(entry.id) != 0) {
                cancelled_timers_.erase(entry.id);
                active_timers_.erase(entry.id);
                continue;
            }
            entry.next_fire += entry.interval;
            auto now = std::chrono::steady_clock::now();
            if (entry.next_fire <= now) {
                // 回调耗时超过周期：跳过积压的触发，避免“补课风暴”。
                entry.next_fire = now + entry.interval;
            }
            timers_.push(std::move(entry));
        }

        std::lock_guard<std::mutex> lock(timers_mutex_);
        RearmTimerLocked();
    }

    void PurgeCancelledLocked() {
        if (cancelled_timers_.empty())
            return;
        std::vector<TimerEntry> kept;
        while (!timers_.empty()) {
            TimerEntry entry = timers_.top();
            timers_.pop();
            if (cancelled_timers_.count(entry.id) == 0) {
                kept.push_back(std::move(entry));
            } else {
                // 只删除“确实从堆中移除”的取消标记。
                // 正在执行的回调对应条目已被弹出，其取消标记必须保留到
                // 回调结束后判断是否重新入堆，否则取消会失效。
                cancelled_timers_.erase(entry.id);
                active_timers_.erase(entry.id);
            }
        }
        for (auto& entry : kept)
            timers_.push(std::move(entry));
    }

    void RearmTimerLocked() {
        PurgeCancelledLocked();
        struct itimerspec its{};
        if (!timers_.empty()) {
            auto now = std::chrono::steady_clock::now();
            auto remaining = timers_.top().next_fire - now;
            if (remaining.count() <= 0) {
                its.it_value.tv_nsec = 1;  // 立即到期
            } else {
                auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    remaining);
                its.it_value.tv_sec =
                    static_cast<time_t>(ns.count() / 1000000000LL);
                its.it_value.tv_nsec =
                    static_cast<long>(ns.count() % 1000000000LL);
            }
        }
        timerfd_settime(timer_fd_, 0, &its, nullptr);
    }

    void DrainEventFd() {
        uint64_t value = 0;
        while (read(event_fd_, &value, sizeof(value)) > 0) {
            // 清空计数即可；eventfd 只用于唤醒。
        }
    }

    void DrainTimerFd() {
        uint64_t expirations = 0;
        while (read(timer_fd_, &expirations, sizeof(expirations)) > 0) {
        }
    }

    void DrainPosted() {
        std::deque<Callback> callbacks;
        {
            std::lock_guard<std::mutex> lock(post_mutex_);
            callbacks.swap(posted_);
        }
        for (auto& cb : callbacks) {
            if (!cb)
                continue;
            try {
                cb();
            } catch (...) {
                IL_ERROR("EventLoop: posted callback threw");
            }
        }
    }

    void Wakeup() {
        if (event_fd_ < 0)
            return;
        uint64_t value = 1;
        ssize_t ignored = write(event_fd_, &value, sizeof(value));
        (void)ignored;
    }

    void CloseFds() {
        if (timer_fd_ >= 0) {
            close(timer_fd_);
            timer_fd_ = -1;
        }
        if (event_fd_ >= 0) {
            close(event_fd_);
            event_fd_ = -1;
        }
        if (epoll_fd_ >= 0) {
            close(epoll_fd_);
            epoll_fd_ = -1;
        }
    }

    int epoll_fd_ = -1;
    int event_fd_ = -1;
    int timer_fd_ = -1;

    std::atomic<bool> running_{false};
    std::mutex lifecycle_mutex_;
    std::thread thread_;

    std::mutex watches_mutex_;
    std::unordered_map<Handle, std::shared_ptr<WatchState>> watches_;
    Handle next_watch_id_ = 1;

    std::recursive_mutex timer_callback_mutex_;
    std::mutex timers_mutex_;
    TimerHeap timers_;
    std::unordered_set<Handle> cancelled_timers_;
    std::unordered_set<Handle> active_timers_;
    Handle next_timer_id_ = 1;

    std::mutex post_mutex_;
    std::deque<Callback> posted_;
};

}  // namespace

std::unique_ptr<EventLoop> CreateLinuxEventLoop() {
    auto loop = std::make_unique<EventLoopLinux>();
    // fds 创建失败时 Start 会返回 kUnavailable；这里仍返回对象以便测试。
    return loop;
}

// 平台无关入口：当前只在 Linux 构建中提供实现。
// 其他平台后续新增同名实现（poll/IOCP/kqueue），核心代码无需改动。
std::unique_ptr<EventLoop> CreatePlatformEventLoop() {
    return CreateLinuxEventLoop();
}

}  // namespace illuminator
