#pragma once
#include "src/control/json_util.h"
#include <stdexcept>
namespace illuminator::runtime {
struct HostConfig {
    control::Json value;
    std::string listen = "127.0.0.1:8090", web_root, plugin_glob = "*.so";
    std::vector<std::string> plugin_dirs{"./plugins",
                                         "/usr/lib/illuminator/plugins"};
    size_t compute_threads = 2, blocking_threads = 2, server_threads = 2;
    size_t ws_queue_bytes = 4194304, ws_queue_frames = 2000;
    size_t max_pending_ops = 64, idempotency_ttl_s = 60, retention_points = 600;
    uint32_t step_budget_us = 300, step_budget_bytes = 65536,
             step_timeout_ms = 3000;
    uint32_t max_series_per_instance = 20000, max_series_total = 200000;
    uint32_t stall_limit = 3, quarantine_after = 6;
    size_t max_records = 20000, max_bytes = 4194304,
           max_global_bytes = 67108864, max_quarantined = 32;
    uint32_t unload_grace_ms = 5000;
    std::string unload_policy = "auto", misfire_policy = "fire_once",
                log_level = "info", log_file;
    std::vector<uint32_t> rollup_windows{1, 10, 60};
};
HostConfig parse_config(const std::string& path);
}  // namespace illuminator::runtime
