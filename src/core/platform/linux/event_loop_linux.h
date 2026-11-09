// ============================================================================
// Linux EventLoop 工厂
// ============================================================================
// 具体实现（epoll + eventfd + timerfd）位于 event_loop_linux.cc，
// 本头文件只暴露工厂函数，避免调用方依赖 Linux 原生类型。
// ============================================================================

#pragma once

#include <memory>

#include "core/engine/event_loop.h"

namespace illuminator {

// 创建 Linux 事件循环。失败返回 nullptr（fd 创建失败），调用方需检查。
std::unique_ptr<EventLoop> CreateLinuxEventLoop();

}  // namespace illuminator
