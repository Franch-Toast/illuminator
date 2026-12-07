#include "src/core/logging.h"

namespace illuminator::core {

void SetLogLevel(LogLevel level) noexcept {
    spdlog::set_level(level);
}

void FlushLogs() noexcept {
    spdlog::default_logger()->flush();
}

}  // namespace illuminator::core
