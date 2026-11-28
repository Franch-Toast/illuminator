#include "src/cli/runtime.h"
#include "src/cli/scheduler_runner.h"
#include "src/cli/scanner.h"
#include "src/server/router.h"
#include "src/core/platform/posix/posix_clock.h"
#include "src/plugin/loader.h"
#include <gtest/gtest.h>
#include <filesystem>
#include <fstream>
#include <future>
namespace illuminator::cli {
namespace {
std::string fixture() {
    return std::filesystem::canonical("src/testkit/fixture_plugin.so").string();
}
bool wait(const std::function<bool()>& f, int ms = 3000) {
    for (int i = 0; i < ms / 5; ++i) {
        if (f())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}
server::Json complete(Runtime& r, const server::Reply& reply) {
    if (reply.status != 202)
        return reply.body;
    auto id = reply.body.at("id").get<std::string>();
    EXPECT_TRUE(wait([&] {
        auto op = r.commands().get(id);
        return op["state"] == "succeeded" || op["state"] == "failed";
    }));
    return r.commands().get(id);
}
HostConfig config() {
    HostConfig c;
    c.value = server::Json::object();
    c.plugin_dirs = {std::filesystem::path(fixture()).parent_path()};
    return c;
}
TEST(Runtime, CreateStepPauseResumeDestroy) {
    Runtime runtime(config());
    ASSERT_TRUE(runtime.start().empty());
    const auto initial_snapshot = runtime.snapshot();
    for (const auto& f : initial_snapshot["features"])
        EXPECT_EQ(f["available"], f["availability"]["can_enable"]);
    server::Router router(runtime, runtime.commands());
    auto first = complete(
        runtime,
        router.handle(
            {"POST",
             "/api/v1/instances",
             R"({"plugin_id":"fixture","instance_id":"cpu","config":"sample","priority":"background","version":"1.0.0"})",
             {}}));
    ASSERT_EQ(first["state"], "succeeded");
    EXPECT_TRUE(wait([&] {
        return runtime.snapshot()["health"]["consumed_batches"].get<int>() >= 2;
    }));
    auto snap = runtime.snapshot();
    ASSERT_EQ(snap["instances"].size(), 1u);
    EXPECT_EQ(snap["instances"][0]["state"], "running");
    EXPECT_EQ(snap["instances"][0]["band"], "background");
    auto metrics = runtime.metrics({});
    ASSERT_FALSE(metrics["series"].empty());
    EXPECT_GT(metrics["series"][0]["points"][0]["t"].get<uint64_t>(),
              1000000000000000000ULL);
    auto pause = complete(
        runtime, router.handle({"PATCH",
                                "/api/v1/instances/cpu",
                                R"({"desired_state":"paused","revision":1})",
                                {{"if-match", "\"rev-1\""}}}));
    ASSERT_EQ(pause["state"], "succeeded");
    EXPECT_EQ(runtime.snapshot()["instances"][0]["state"], "paused");
    auto current =
        runtime.snapshot()["instances"][0]["applied_revision"].get<unsigned>();
    auto body = server::Json{
        {"desired_state", "running"},
        {"revision",
         current}}.dump();
    auto resumed = complete(
        runtime,
        router.handle(
            {"PATCH",
             "/api/v1/instances/cpu",
             body,
             {{"if-match", "\"rev-" + std::to_string(current) + "\""}}}));
    ASSERT_EQ(resumed["state"], "succeeded");
    auto erased = complete(
        runtime, router.handle({"DELETE", "/api/v1/instances/cpu", "", {}}));
    EXPECT_EQ(erased["state"], "succeeded");
    EXPECT_TRUE(runtime.snapshot()["instances"].empty());
    EXPECT_TRUE(runtime.dictionary().empty());
    EXPECT_TRUE(runtime.metrics({})["series"].empty());
    runtime.stop();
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
    const auto start = server::steady_ns();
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
}  // namespace illuminator::cli
namespace illuminator::cli {
TEST(Runtime, BlockedConfigureDoesNotDelayOtherTicksOrWatchdog) {
    HostConfig c;
    c.value = server::Json::object();
    c.step_timeout_ms = 100;
    c.stall_limit = 10;
    c.quarantine_after = 20;
    c.plugin_dirs = {
        std::filesystem::canonical("src/cli/timing_fixture.so").parent_path()};
    Runtime runtime(c);
    ASSERT_TRUE(runtime.start().empty());
    server::Router router(runtime, runtime.commands());
    auto create = [&](const char* id, server::Json cfg) {
        return router.handle({"POST",
                              "/api/v1/instances",
                              server::Json{{"plugin_id", "timing_fixture"},
                                           {"instance_id", id},
                                           {"config", cfg}}
                                  .dump(),
                              {}});
    };
    auto fast = create("fast", {{"interval_ms", 100}});
    ASSERT_EQ(fast.status, 202);
    for (int n = 0; n < 400 && runtime.commands().get(
                                   fast.body["id"])["state"] != "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto slow = create("slow", {{"interval_ms", 100}, {"step_block_ms", 2500}});
    ASSERT_EQ(slow.status, 202);
    for (int n = 0; n < 400 && runtime.commands().get(
                                   slow.body["id"])["state"] != "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto before =
        runtime.snapshot()["health"]["consumed_batches"].get<uint64_t>();
    auto blocked = create("blocked", {{"configure_block_ms", 1500}});
    ASSERT_EQ(blocked.status, 202);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_EQ(runtime.commands().get(blocked.body["id"])["state"], "running");
    const auto during = runtime.snapshot();
    EXPECT_GE(during["health"]["consumed_batches"].get<uint64_t>(), before + 5);
    EXPECT_GE(during["health"]["stalled_count"].get<uint64_t>(), 1u);
    for (int n = 0; n < 400 && runtime.commands().get(
                                   blocked.body["id"])["state"] != "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // Let the deliberately blocked native step finish before the shutdown
    // barrier.
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    runtime.stop();
}
}  // namespace illuminator::cli
namespace illuminator::cli {
TEST(Runtime, BlockedNativeConfigureExposesDeadlineWithoutReleasingTarget) {
    HostConfig config;
    config.value = server::Json::object();
    config.plugin_dirs = {
        std::filesystem::canonical("src/cli/timing_fixture.so").parent_path()};
    Runtime runtime(config);
    ASSERT_TRUE(runtime.start().empty());
    server::Command command{"",
                            "instance_create",
                            "blocked-deadline",
                            {{"plugin_id", "timing_fixture"},
                             {"config", {{"configure_block_ms", 1000}}}},
                            0,
                            1};
    command.deadline_ns = server::steady_ns() + 100000000;
    const auto reply = runtime.commands().submit(command, "", "");
    ASSERT_EQ(reply.status, 202);
    const auto id = reply.body["id"].get<std::string>();
    ASSERT_TRUE(wait(
        [&] { return runtime.commands().get(id)["state"] == "running"; }, 100));
    ASSERT_TRUE(wait(
        [&] { return runtime.commands().get(id)["state"] == "failed"; }, 500));
    const auto timeout = runtime.commands().get(id);
    EXPECT_EQ(timeout["error"]["code"], "timeout");
    EXPECT_EQ(timeout["execution_pending"], true);
    EXPECT_FALSE(runtime.commands().active("blocked-deadline").is_null());
    ASSERT_TRUE(wait(
        [&] {
            return !runtime.commands().get(id).value("execution_pending", true);
        },
        2000));
    EXPECT_EQ(runtime.commands().get(id)["state"], "failed");
    EXPECT_TRUE(runtime.commands().active("blocked-deadline").is_null());
    EXPECT_EQ(runtime.snapshot()["instances"].size(), 1u);
    runtime.stop();
}
}  // namespace illuminator::cli
