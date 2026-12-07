#ifndef ILLUMINATOR_SRC_CORE_LOGGING_H_
#define ILLUMINATOR_SRC_CORE_LOGGING_H_

#include <utility>

#include <spdlog/common.h>
#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace illuminator::core {

using LogLevel = spdlog::level::level_enum;

void SetLogLevel(LogLevel level) noexcept;
void FlushLogs() noexcept;

template <typename... Args>
void Log(LogLevel level, fmt::format_string<Args...> format, Args&&... args) {
    spdlog::log(level, format, std::forward<Args>(args)...);
}

}  // namespace illuminator::core

#define IL_LOG_TRACE(...) \
    ::illuminator::core::Log(spdlog::level::trace, __VA_ARGS__)
#define IL_LOG_DEBUG(...) \
    ::illuminator::core::Log(spdlog::level::debug, __VA_ARGS__)
#define IL_LOG_INFO(...) \
    ::illuminator::core::Log(spdlog::level::info, __VA_ARGS__)
#define IL_LOG_WARN(...) \
    ::illuminator::core::Log(spdlog::level::warn, __VA_ARGS__)
#define IL_LOG_ERROR(...) \
    ::illuminator::core::Log(spdlog::level::err, __VA_ARGS__)
#define IL_LOG_CRITICAL(...) \
    ::illuminator::core::Log(spdlog::level::critical, __VA_ARGS__)

#endif  // ILLUMINATOR_SRC_CORE_LOGGING_H_
