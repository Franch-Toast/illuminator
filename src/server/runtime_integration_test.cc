#include "src/runtime/runtime.h"
#include "src/server/router.h"
#include "src/server/ws/hub.h"
#include "src/control/read_model.h"
#include <gtest/gtest.h>
#include <filesystem>
#include <functional>
#include <thread>
namespace illuminator::server {
using runtime::HostConfig;
using runtime::Runtime;
namespace {
Json operation(Runtime& runtime, const std::string& id) {
    auto value = runtime.commands().get(id);
    return value ? control::operation_json(*value) : Json(nullptr);
}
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
Json complete(Runtime& r, const Reply& reply) {
    if (reply.status != 202)
        return reply.body;
    auto id = reply.body.at("id").get<std::string>();
    EXPECT_TRUE(wait([&] {
        auto op = operation(r, id);
        return op["state"] == "succeeded" || op["state"] == "failed";
    }));
    return operation(r, id);
}
HostConfig config() {
    HostConfig c;
    c.value = Json::object();
    c.plugin_dirs = {std::filesystem::path(fixture()).parent_path()};
    return c;
}
TEST(Runtime, CreateStepPauseResumeDestroy) {
    auto hub = std::make_shared<ws::Hub>();
    Runtime runtime(config(), hub);
    ASSERT_TRUE(runtime.start().empty());
    const auto initial_snapshot = runtime.snapshot();
    for (const auto& f : initial_snapshot["features"])
        EXPECT_EQ(f["available"], f["availability"]["can_enable"]);
    Router router(runtime, runtime.commands());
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
    auto body =
        Json{{"desired_state", "running"}, {"revision", current}}.dump();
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
    EXPECT_TRUE(hub->dictionary().empty());
    EXPECT_TRUE(runtime.metrics({})["series"].empty());
    runtime.stop();
}
}  // namespace
}  // namespace illuminator::server
namespace illuminator::server {
TEST(Runtime, BlockedConfigureDoesNotDelayOtherTicksOrWatchdog) {
    HostConfig c;
    c.value = Json::object();
    c.step_timeout_ms = 100;
    c.stall_limit = 10;
    c.quarantine_after = 20;
    c.plugin_dirs = {
        std::filesystem::canonical("src/cli/timing_fixture.so").parent_path()};
    Runtime runtime(c, std::make_shared<ws::Hub>());
    ASSERT_TRUE(runtime.start().empty());
    Router router(runtime, runtime.commands());
    auto create = [&](const char* id, Json cfg) {
        return router.handle({"POST",
                              "/api/v1/instances",
                              Json{{"plugin_id", "timing_fixture"},
                                   {"instance_id", id},
                                   {"config", cfg}}
                                  .dump(),
                              {}});
    };
    auto fast = create("fast", {{"interval_ms", 100}});
    ASSERT_EQ(fast.status, 202);
    for (int n = 0;
         n < 400 &&
         operation(runtime, fast.body["id"].get<std::string>())["state"] !=
             "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    auto slow = create("slow", {{"interval_ms", 100}, {"step_block_ms", 2500}});
    ASSERT_EQ(slow.status, 202);
    for (int n = 0;
         n < 400 &&
         operation(runtime, slow.body["id"].get<std::string>())["state"] !=
             "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto before =
        runtime.snapshot()["health"]["consumed_batches"].get<uint64_t>();
    auto blocked = create("blocked", {{"configure_block_ms", 1500}});
    ASSERT_EQ(blocked.status, 202);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    EXPECT_EQ(
        operation(runtime, blocked.body["id"].get<std::string>())["state"],
        "running");
    const auto during = runtime.snapshot();
    EXPECT_GE(during["health"]["consumed_batches"].get<uint64_t>(), before + 5);
    EXPECT_GE(during["health"]["stalled_count"].get<uint64_t>(), 1u);
    for (int n = 0;
         n < 400 &&
         operation(runtime, blocked.body["id"].get<std::string>())["state"] !=
             "succeeded";
         ++n)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // Let the deliberately blocked native step finish before the shutdown
    // barrier.
    std::this_thread::sleep_for(std::chrono::milliseconds(1300));
    runtime.stop();
}
}  // namespace illuminator::server
namespace illuminator::server {
TEST(Runtime, BlockedNativeConfigureExposesDeadlineWithoutReleasingTarget) {
    HostConfig config;
    config.value = Json::object();
    config.plugin_dirs = {
        std::filesystem::canonical("src/cli/timing_fixture.so").parent_path()};
    Runtime runtime(config, std::make_shared<ws::Hub>());
    ASSERT_TRUE(runtime.start().empty());
    control::Command command(control::CommandKind::kCreateInstance,
                             "blocked-deadline");
    command.plugin_id = "timing_fixture";
    command.config = Json{{"configure_block_ms", 1000}};
    command.deadline_ns = control::steady_ns() + 100000000;
    const auto reply = runtime.commands().submit(command);
    ASSERT_EQ(reply.state, control::SubmissionState::kAccepted);
    const auto id = reply.operation->id;
    ASSERT_TRUE(wait(
        [&] { return operation(runtime, id)["state"] == "running"; }, 100));
    ASSERT_TRUE(
        wait([&] { return operation(runtime, id)["state"] == "failed"; }, 500));
    const auto timeout = operation(runtime, id);
    EXPECT_EQ(timeout["error"]["code"], "timeout");
    EXPECT_EQ(timeout["execution_pending"], true);
    EXPECT_TRUE(runtime.commands().active(
        {control::Resource::kInstance, "blocked-deadline"}));
    ASSERT_TRUE(wait(
        [&] {
            return !operation(runtime, id).value("execution_pending", true);
        },
        2000));
    EXPECT_EQ(operation(runtime, id)["state"], "failed");
    EXPECT_FALSE(runtime.commands().active(
        {control::Resource::kInstance, "blocked-deadline"}));
    EXPECT_EQ(runtime.snapshot()["instances"].size(), 1u);
    runtime.stop();
}
}  // namespace illuminator::server

namespace illuminator::server {
TEST(Runtime, FeatureDisableLeavesUnrelatedSameNameInstanceRunning) {
    Runtime runtime(config(), std::make_shared<ws::Hub>());
    ASSERT_TRUE(runtime.start().empty());
    Router router(runtime, runtime.commands());
    const std::string feature = "/api/v1/features/fixture";
    const std::string standalone = "/api/v1/instances/fixture";
    auto request = [&](const std::string& method, const std::string& target,
                       const std::string& body = "") {
        return router.handle({method, target, body, {}});
    };
    ASSERT_EQ(
        complete(
            runtime,
            request(
                "POST", "/api/v1/instances",
                R"({"plugin_id":"fixture","id":"fixture","config":"sample"})"))
            ["state"],
        "succeeded");
    const auto instance = request("GET", standalone).body;
    ASSERT_TRUE(instance["owner_feature"].is_null());
    const auto disabled = request("GET", feature).body;
    EXPECT_EQ(disabled["state"], "disabled");
    EXPECT_TRUE(disabled["instances"].empty());

    const auto reply =
        request("POST", feature + ":enable", R"({"config":"sample"})");
    ASSERT_EQ(reply.status, 202);
    EXPECT_EQ(reply.headers.at("X-Instance-Id"), "feature-fixture");
    ASSERT_EQ(complete(runtime, reply)["state"], "succeeded");
    const auto owned = request("GET", feature).body["instances"];
    ASSERT_EQ(owned.size(), 1u);
    EXPECT_EQ(owned[0]["id"], "feature-fixture");
    EXPECT_EQ(owned[0]["owner_feature"], "fixture");
    EXPECT_NE(owned[0]["stream_id"], instance["stream_id"]);

    ASSERT_EQ(
        complete(runtime, request("POST", feature + ":disable", "{}"))["state"],
        "succeeded");
    const auto remaining = request("GET", standalone);
    ASSERT_EQ(remaining.status, 200);
    EXPECT_EQ(remaining.body["stream_id"], instance["stream_id"]);
    EXPECT_EQ(remaining.body["state"], "running");
    EXPECT_EQ(request("GET", "/api/v1/instances/feature-fixture").status, 404);
}

TEST(Runtime, ManagedInstanceConfigSurvivesDisableAndReenable) {
    auto cfg = config();
    cfg.plugin_dirs.push_back(
        std::filesystem::canonical("src/plugins/cpu_proc/cpu_proc.so")
            .parent_path());
    Runtime runtime(cfg, std::make_shared<ws::Hub>());
    ASSERT_TRUE(runtime.start().empty());
    Router router(runtime, runtime.commands());
    const std::string feature = "/api/v1/features/cpu_proc";
    auto enable = [&](const std::string& body) {
        return complete(runtime,
                        router.handle({"POST", feature + ":enable", body, {}}));
    };
    ASSERT_EQ(enable(R"({"config":{"interval_ms":1000}})")["state"],
              "succeeded");
    const auto first = router.handle({"GET", feature, "", {}}).body;
    const auto stream = first["instances"][0]["stream_id"];
    auto body = Json{{"config", first["config"]}, {"revision", 1}};
    body["config"]["interval_ms"] = 500;
    Request patch{"PATCH",
                  "/api/v1/instances/cpu_proc",
                  body.dump(),
                  {{"if-match", "\"rev-1\""}}};
    ASSERT_EQ(complete(runtime, router.handle(patch))["state"], "succeeded");
    EXPECT_EQ(router.handle(patch).status, 412);
    const auto changed = router.handle({"GET", feature, "", {}}).body;
    EXPECT_EQ(changed["config"]["interval_ms"], 500);
    EXPECT_EQ(changed["revision"], 2);
    EXPECT_EQ(changed["desired_revision"], 2);
    ASSERT_EQ(complete(runtime,
                       router.handle(
                           {"POST", feature + ":disable", "{}", {}}))["state"],
              "succeeded");
    const auto disabled = router.handle({"GET", feature, "", {}}).body;
    EXPECT_EQ(disabled["config"]["interval_ms"], 500);
    EXPECT_EQ(disabled["revision"], 2);
    ASSERT_EQ(enable("{}")["state"], "succeeded");
    const auto resumed = router.handle({"GET", feature, "", {}}).body;
    EXPECT_EQ(resumed["revision"], 3);
    EXPECT_EQ(resumed["instances"][0]["config"]["interval_ms"], 500);
    EXPECT_NE(resumed["instances"][0]["stream_id"], stream);
    ASSERT_EQ(complete(runtime, router.handle({"DELETE",
                                               "/api/v1/instances/cpu_proc",
                                               "",
                                               {}}))["state"],
              "succeeded");
    const auto removed = router.handle({"GET", feature, "", {}}).body;
    EXPECT_EQ(removed["state"], "disabled");
    EXPECT_EQ(removed["desired_enabled"], false);
    EXPECT_EQ(removed["revision"], 3);
}
}  // namespace illuminator::server
