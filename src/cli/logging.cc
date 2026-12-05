#include "src/cli/logging.h"
#include "src/core/logging.h"
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>
namespace illuminator::cli {
void configure_logging(const runtime::HostConfig& config) {
    std::vector<spdlog::sink_ptr> sinks{
        std::make_shared<spdlog::sinks::stderr_color_sink_mt>()};
    if (!config.log_file.empty())
        sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            config.log_file, 16 * 1024 * 1024, 5));
    spdlog::set_default_logger(std::make_shared<spdlog::logger>(
        "illuminator", sinks.begin(), sinks.end()));
    core::SetLogLevel(spdlog::level::from_str(config.log_level));
}
}  // namespace illuminator::cli
