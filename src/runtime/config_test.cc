#include "src/runtime/config.h"
#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <cstdlib>
namespace illuminator::runtime {
TEST(Config, ParsesConfiguredPoliciesAndRejectsFieldErrors) {
    auto path = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "host.yaml";
    std::ofstream(path) << R"(listen: 127.0.0.1:8090
plugin_glob: '*.so'
backpressure: {max_records: 100, max_bytes: 4096, max_global_bytes: 65536}
plugins: {unload_policy: strict, unload_grace_ms: 10, max_quarantined: 5}
scheduler: {misfire_policy: backfill}
logging: {level: warn}
data: {rollup_windows: [1, 3]}
features: {cpu_proc: {enabled: true}}
)";
    auto c = parse_config(path);
    EXPECT_EQ(c.max_records, 100u);
    EXPECT_EQ(c.max_global_bytes, 65536u);
    EXPECT_EQ(c.unload_policy, "strict");
    EXPECT_EQ(c.misfire_policy, "backfill");
    EXPECT_EQ(c.log_level, "warn");
    EXPECT_EQ(c.rollup_windows, (std::vector<uint32_t>{1, 3}));
    std::ofstream(path) << "runtime: {compute_threads: 0}\n";
    try {
        parse_config(path);
        FAIL() << "accepted zero workers";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("runtime.compute_threads"),
                  std::string::npos);
    }
    std::ofstream(path) << "scheduler: {misfire_policy: nope}\n";
    EXPECT_THROW(parse_config(path), std::invalid_argument);
    std::ofstream(path) << "logging: {level: nope}\n";
    EXPECT_THROW(parse_config(path), std::invalid_argument);
}
}  // namespace illuminator::runtime
namespace illuminator::runtime {
TEST(Config, PreservesConfiguredWebRootForServeSelection) {
    const auto path =
        std::filesystem::path(std::getenv("TEST_TMPDIR")) / "web-config.yaml";
    std::ofstream(path) << "web_root: /configured/dist\n";
    const auto config = parse_config(path);
    EXPECT_EQ(config.web_root, "/configured/dist");
    EXPECT_EQ(config.value["web_root"], "/configured/dist");
}
}  // namespace illuminator::runtime
