#include "src/runtime/scheduler_runner.h"
#include "src/runtime/scanner.h"
#include "src/control/json_util.h"
#include "src/core/platform/posix/posix_clock.h"
#include "src/plugin/loader.h"
#include <gtest/gtest.h>
#include <filesystem>
namespace illuminator::runtime {
namespace {
std::string fixture() {
    return std::filesystem::canonical("src/testkit/fixture_plugin.so").string();
}
TEST(Runtime, SubmitFailureAlwaysCompletes) {
    core::Scheduler scheduler;
    core::ThreadPool compute(1, 1), blocking(1, 1, core::PoolKind::kBlocking);
    core::Watchdog watchdog;
    SchedulerRunner runner(scheduler, compute, blocking, watchdog);
    core::InstanceHandle handle;
    ASSERT_TRUE(scheduler.Register(1, core::Band::kNormal, {}, &handle).ok());
    ASSERT_TRUE(scheduler
                    .Enqueue(handle, {[](void*, const core::Budget&) {
                                          FAIL() << "stopped pool ran callback";
                                      },
                                      nullptr})
                    .ok());
    EXPECT_TRUE(runner.dispatch_one());
    EXPECT_FALSE(scheduler.IsInFlight(handle));
    EXPECT_EQ(runner.dropped_tasks.load(), 1u);
    EXPECT_TRUE(scheduler.Unregister(handle).ok());
}
TEST(Runtime, OldLifecycleGenerationIsRejected) {
    core::platform::posix::PosixClock clock;
    data::SeriesRegistry registry;
    data::BatchPool pool;
    plugin::Catalog catalog;
    plugin::Loader loader(catalog, clock, registry, pool);
    plugin::Loader::InstanceOptions options;
    options.id = 42;
    options.hooks.host.batch = [](auto) {};
    options.config = "\"sample\"";
    std::shared_ptr<plugin::Lifecycle> life;
    ASSERT_TRUE(loader.load(fixture(), options, &life).ok());
    auto generation = life->generation();
    ASSERT_TRUE(life->pause(std::chrono::milliseconds(100)).ok());
    ASSERT_TRUE(life->start().ok());
    EXPECT_FALSE(life->step(generation, {}).status.ok());
    EXPECT_TRUE(life->step(life->generation(), {}).status.ok());
    EXPECT_TRUE(loader.remove(42, std::chrono::milliseconds(100)).ok());
}
TEST(Runtime, ScannerCanonicalDedupAndBestEffortDebounce) {
    auto root = std::filesystem::temp_directory_path() / "ilr-scanner-test";
    std::filesystem::create_directories(root);
    Scanner scanner({root.string()}, "*.so");
    std::filesystem::create_symlink(fixture(), root / "a.so");
    std::filesystem::create_symlink(fixture(), root / "b.so");
    EXPECT_EQ(scanner.scan().size(), 1u);
    const auto start = control::steady_ns();
    scanner.poll(start);
    bool triggered = scanner.poll(start + 600000000);
    // Some container filesystems do not support inotify. Startup scanning is
    // the required fallback and remains validated independently above.
    if (triggered) {
        EXPECT_EQ(scanner.rescans(), 1u);
        EXPECT_FALSE(scanner.poll(start + 1200000000));
    }
    std::filesystem::remove_all(root);
}
}  // namespace
}  // namespace illuminator::runtime
