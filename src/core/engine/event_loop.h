// ============================================================================
// Illuminator EventLoop — 薄平台事件循环抽象
// ============================================================================
//
// EventLoop 只负责“等待与通知”，不执行模块业务：
//   - Watch/Unwatch：监听文件描述符可读/可写（如 eBPF ring buffer fd、管道）
//   - AddTimer/AddRepeating/CancelTimer：一次性与周期性定时
//   - Post：把回调投递到事件线程执行（用于跨线程唤醒）
//
// 设计原则：
//   1. 回调只做通知/投递（例如把业务事件放入 Pipeline
//   队列），不得阻塞、不得执行
//      采集/写入等业务操作；业务统一在 ProcessPool/SinkPool。
//   2. 句柄由调用方持有：Watch 返回 WatchId，Unwatch 返回后保证不再有该
//      句柄的回调访问调用方资源；Timer 同理。
//   3. 句柄 0 表示无效，首个句柄从 1 开始（避免与哨兵值冲突）。
//   4. 接口不包含任何平台头文件；具体后端由 CreatePlatformEventLoop() 提供。
//
// Linux 后端使用 epoll + eventfd + timerfd；QNX/Windows/macOS 后续按同一
// 接口实现（poll / IOCP / kqueue）。
// ============================================================================

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

#include "core/common/status.h"

namespace illuminator {

// ---- 事件位 ----
enum class EventBits : uint32_t {
    kNone = 0,
    kReadable = 1u << 0,
    kWritable = 1u << 1,
    kError = 1u << 2,
    kHangup = 1u << 3,
    kOneShot = 1u << 4,  // 分发一次后等待 Rearm，防止可读 fd 重复淹没业务队列
};

inline EventBits operator|(EventBits a, EventBits b) {
    return static_cast<EventBits>(static_cast<uint32_t>(a) |
                                  static_cast<uint32_t>(b));
}
inline EventBits& operator|=(EventBits& a, EventBits b) {
    a = a | b;
    return a;
}
inline bool HasEvent(EventBits value, EventBits bit) {
    return (static_cast<uint32_t>(value) & static_cast<uint32_t>(bit)) != 0;
}

// ---- 事件循环接口 ----
class EventLoop {
   public:
    using Handle = uint64_t;
    using Callback = std::function<void()>;
    using EventCallback = std::function<void(EventBits)>;

    virtual ~EventLoop() = default;

    // 启动事件线程。可重复调用（第二次返回 kAlreadyExists）。
    virtual Status Start() = 0;

    // 停止事件线程并等待其退出。Stop 返回后不再有任何回调。
    // 可重复调用；Stop 之后 Start 的行为由实现决定（当前实现支持重启）。
    virtual Status Stop() = 0;

    virtual bool IsRunning() const = 0;

    // 监听 fd。成功时 *out_handle 非 0。
    // callback 在事件线程执行；Unwatch 返回后不会再被调用。
    virtual Status Watch(Handle* out_handle, int fd, EventBits events,
                         EventCallback callback) = 0;

    // 撤销监听。等待当前正在执行的回调结束（若在回调内调用自身会返回
    // kWouldBlock，避免自等待死锁）。
    virtual Status Unwatch(Handle handle) = 0;

    virtual Status Rearm(Handle handle) = 0;

    // 一次性定时器：delay 后执行一次。
    virtual StatusOr<Handle> AddTimer(std::chrono::nanoseconds delay,
                                      Callback callback) = 0;

    // 周期性定时器：首次在 interval 后触发，之后每隔 interval 触发。
    virtual StatusOr<Handle> AddRepeating(std::chrono::nanoseconds interval,
                                          Callback callback) = 0;

    // 取消并等待外部调用时已进入的回调退出；回调内可取消自身。
    virtual Status CancelTimer(Handle handle) = 0;

    // 把回调投递到事件线程执行。可从任意线程调用。
    virtual Status Post(Callback callback) = 0;
};

// 创建当前平台的事件循环实现。非 Linux 平台在实现完成前返回 nullptr
// 或 kUnimplemented 的具体实现，调用方必须检查。
std::unique_ptr<EventLoop> CreatePlatformEventLoop();

}  // namespace illuminator
