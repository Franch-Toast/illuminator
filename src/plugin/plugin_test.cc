#include <gtest/gtest.h>

#include <dlfcn.h>

#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <thread>

#include "src/data/aggregator.h"
#include "src/data/status_map.h"
#include "src/plugin/loader.h"
#include "src/testkit/manual_clock.h"

namespace illuminator::plugin {
namespace {

using core::StatusCode;
using namespace std::chrono_literals;

std::string fixture_path(const char* filename = "fixture_plugin.so") {
    const char* root = std::getenv("TEST_SRCDIR");
    const std::filesystem::path base =
        root ? std::filesystem::path(root) / std::getenv("TEST_WORKSPACE")
             : std::filesystem::current_path();
    return std::filesystem::weakly_canonical(base / "src/testkit" / filename);
}

bool mapped(const std::string& path) {
    void* handle = dlopen(path.c_str(), RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        return false;
    dlclose(handle);
    return true;
}

struct PluginTest : testing::Test {
    Catalog catalog;
    testkit::ManualClock clock{1234567000};
    data::SeriesRegistry registry;
    data::BatchPool pool{4, 128};
    const std::string path = fixture_path();
};

TEST_F(PluginTest, NegotiatesMinorAndChecksAllDescriptorFields) {
    const auto descriptor_handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    ASSERT_NE(descriptor_handle, nullptr);
    const auto close = [](void* handle) { dlclose(handle); };
    std::unique_ptr<void, decltype(close)> handle(descriptor_handle, close);
    const auto entry = reinterpret_cast<const il_plugin_v1* (*)()>(
        dlsym(handle.get(), "il_plugin_entry"));
    ASSERT_NE(entry, nullptr);
    const auto baseline = *entry();
    ASSERT_EQ(Loader::validate(&baseline, path, false).state,
              CatalogState::kAvailable);

    auto descriptor = baseline;
    descriptor.struct_size += 128;
    descriptor.abi_minor += 8;
    auto validated = Loader::validate(&descriptor, path, false);
    EXPECT_EQ(validated.abi_minor, IL_ABI_MINOR + 8);
    EXPECT_EQ(validated.state, CatalogState::kAvailable);
    descriptor = baseline;
    descriptor.struct_size = offsetof(il_plugin_v1, destroy);
    EXPECT_EQ(Loader::validate(&descriptor, path, false).reason,
              "struct_too_small");
    descriptor = baseline;
    descriptor.abi_major = 2;
    EXPECT_EQ(Loader::validate(&descriptor, path, false).reason,
              "abi_major_mismatch: plugin=2 host=1");

    const auto null_function = [&](auto member, const char* reason) {
        auto bad = baseline;
        bad.*member = nullptr;
        EXPECT_EQ(Loader::validate(&bad, path, false).reason, reason);
    };
    null_function(&il_plugin_v1::create, "fn_null: create");
    null_function(&il_plugin_v1::configure, "fn_null: configure");
    null_function(&il_plugin_v1::start, "fn_null: start");
    null_function(&il_plugin_v1::step, "fn_null: step");
    null_function(&il_plugin_v1::pause, "fn_null: pause");
    null_function(&il_plugin_v1::stop, "fn_null: stop");
    null_function(&il_plugin_v1::destroy, "fn_null: destroy");

    const auto bad_text = [&](il_str il_plugin_v1::*member, il_str value,
                              const char* reason) {
        auto bad = baseline;
        bad.*member = value;
        EXPECT_EQ(Loader::validate(&bad, path, false).reason, reason);
    };
    bad_text(&il_plugin_v1::id, {}, "schema_invalid: id");
    bad_text(&il_plugin_v1::version, {}, "schema_invalid: version");
    bad_text(&il_plugin_v1::config_schema_json, data::to_abi("{\"oops\": 01}"),
             "schema_invalid: config_schema_json");
    bad_text(&il_plugin_v1::metric_schema_json,
             data::to_abi("{\"metrics\":[1]}"),
             "schema_invalid: metric_schema_json");
    bad_text(&il_plugin_v1::ui_schema_json, data::to_abi("{\"panels\":[],}"),
             "schema_invalid: ui_schema_json");

    descriptor = baseline;
    descriptor.kind = IL_KIND__MAX;
    EXPECT_EQ(Loader::validate(&descriptor, path, false).reason,
              "kind_invalid");
    descriptor = baseline;
    descriptor.capabilities = IL_CAP__MAX;
    EXPECT_EQ(Loader::validate(&descriptor, path, false).reason,
              "capabilities_unknown");
    descriptor.capabilities = IL_CAP_PROFILE | IL_CAP_NEEDS_ROOT;
    validated = Loader::validate(&descriptor, path, false);
    EXPECT_EQ(validated.state, CatalogState::kAvailable);
    EXPECT_TRUE(validated.needs_root_unmet);
    EXPECT_FALSE(Loader::validate(&descriptor, path, true).needs_root_unmet);
}

TEST_F(PluginTest, DlopenSymbolAndNullEntryFailuresRemainVisibleAndUnmapped) {
    Loader loader(catalog, clock, registry, pool);
    std::shared_ptr<Lifecycle> instance;
    for (const auto& [name, reason] : {
             std::pair{"missing.so", "dlopen_failed:"},
             std::pair{"fixture_no_entry.so", "symbol_missing:"},
             std::pair{"fixture_null_entry.so", "entry_null"},
         }) {
        const auto path = fixture_path(name);
        EXPECT_EQ(loader.load(path, {}, &instance).code(), StatusCode::kIo);
        ASSERT_FALSE(instance);
        EXPECT_FALSE(mapped(path));
        const auto snapshot = catalog.snapshot();
        const auto entry = snapshot->paths.find(path);
        ASSERT_NE(entry, snapshot->paths.end());
        EXPECT_EQ(entry->second.state, CatalogState::kFailed);
        EXPECT_EQ(entry->second.reason.find(reason), 0);
    }
    EXPECT_EQ(loader.handle_count(), 0);
}

TEST_F(PluginTest,
       RollbackAtEachStagePreservesAvailableSnapshotAndReleasesHandle) {
    Loader loader(catalog, clock, registry, pool);
    ASSERT_TRUE(loader.discover(path).ok());
    const auto original = catalog.snapshot();
    ASSERT_EQ(original->paths.at(path).state, CatalogState::kAvailable);
    std::shared_ptr<Lifecycle> instance;
    size_t events = 0;
    for (const auto configs :
         {"\"create\"", "\"null\"", "\"dry\"", "\"config\"", "\"start\""}) {
        Loader::InstanceOptions options;
        options.id = 1;
        options.config = configs;
        options.hooks.state_changed = [&](LifecycleEvent) { ++events; };
        EXPECT_FALSE(loader.load(path, options, &instance).ok());
        EXPECT_FALSE(instance);
        EXPECT_EQ(events, 0);
        EXPECT_EQ(loader.handle_count(), 1);
        EXPECT_EQ(catalog.snapshot()->paths.at(path).state,
                  CatalogState::kFailed);
        EXPECT_EQ(catalog.snapshot()->paths.at(path).references, 0);
        ASSERT_TRUE(loader.collect().ok());
        EXPECT_TRUE(mapped(path));
        clock.Advance(5000000000);
        ASSERT_TRUE(loader.collect().ok());
        EXPECT_EQ(loader.handle_count(), 0);
        EXPECT_FALSE(mapped(path));
        EXPECT_EQ(original->paths.at(path).state, CatalogState::kAvailable);
    }
    Loader::InstanceOptions success;
    success.id = 1;
    ASSERT_TRUE(loader.load(path, success, &instance).ok());
    const auto loaded = catalog.snapshot();
    Loader::InstanceOptions failure;
    failure.id = 2;
    failure.config = "\"create\"";
    std::shared_ptr<Lifecycle> rejected;
    EXPECT_FALSE(loader.load(path, failure, &rejected).ok());
    const auto rolled_back = catalog.snapshot();
    EXPECT_EQ(rolled_back->paths.at(path).state, CatalogState::kLoaded);
    EXPECT_EQ(rolled_back->paths.at(path).references, 1);
    EXPECT_EQ(rolled_back->load_errors.at(path).state, CatalogState::kFailed);
    EXPECT_TRUE(loaded->load_errors.empty());
    ASSERT_TRUE(loader.remove(1, 1s).ok());
}

TEST_F(PluginTest, LifecycleStepPauseResumeReconfigureAndFinalSample) {
    std::vector<LifecycleEvent> events;
    std::vector<data::BatchPool::Batch> batches;
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 0, 32});
    Loader::InstanceOptions options;
    options.id = 5;
    options.run = false;
    options.config = "\"sample\"";
    options.hooks.state_changed = [&](LifecycleEvent event) {
        events.push_back(event);
    };
    options.hooks.host.batch = [&](data::BatchPool::Batch batch) {
        batches.push_back(std::move(batch));
    };
    std::shared_ptr<Lifecycle> instance;
    ASSERT_TRUE(loader.load(path, options, &instance).ok());
    EXPECT_EQ(instance->state(), InstanceState::kConfigured);
    EXPECT_EQ(instance->step(instance->generation(), {}).status.code(),
              StatusCode::kState);
    ASSERT_TRUE(instance->start().ok());
    auto generation = instance->generation();
    const auto first = instance->step(generation, {});
    EXPECT_TRUE(first.status.ok());
    EXPECT_EQ(first.bytes_written, 64);
    EXPECT_EQ(instance->step_more_ignored(), 1);
    const auto wrong_lane = std::async(std::launch::async, [&] {
                                return instance->pause(1s);
                            }).get();
    EXPECT_EQ(wrong_lane.code(), StatusCode::kState);
    ASSERT_TRUE(instance->pause(1s).ok());
    EXPECT_EQ(instance->state(), InstanceState::kPaused);
    ASSERT_TRUE(instance->start().ok());
    EXPECT_EQ(instance->step(generation, {}).status.code(), StatusCode::kState);
    EXPECT_EQ(instance->configure("\"config\"", false, 2, 1s).code(),
              StatusCode::kConfiguration);
    EXPECT_EQ(instance->applied_revision(), 1);
    ASSERT_TRUE(instance->configure("{}", false, 3, 1s).ok());
    EXPECT_EQ(instance->applied_revision(), 3);
    ASSERT_TRUE(loader.remove(5, 1s).ok());
    EXPECT_EQ(instance->state(), InstanceState::kStopped);
    EXPECT_TRUE(mapped(path));
    ASSERT_EQ(batches.size(), 2);
    EXPECT_EQ(batches[0].data()[24], 0);
    EXPECT_EQ(batches[1].data()[24], data::kBatchFinal);
    data::Aggregator aggregator;
    ASSERT_TRUE(aggregator.consume(batches[1]).ok());
    const auto dictionary = batches[1].series().snapshot();
    ASSERT_EQ(dictionary->size(), 1);
    EXPECT_EQ(dictionary->front()->unit, "count");
    EXPECT_EQ(events.front().from, InstanceState::kDiscovered);
    EXPECT_EQ(events.back().to, InstanceState::kStopped);
    EXPECT_EQ(pool.checked_out(), 2);
    batches.clear();
    EXPECT_EQ(pool.checked_out(), 0);
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_FALSE(mapped(path));
    ASSERT_TRUE(loader.load(path, options, &instance).ok());
    ASSERT_TRUE(loader.remove(5, 1s).ok());
}

TEST_F(PluginTest, UnloadFencesInflightStepAndQuarantinesAfterTimeout) {
    const auto tmp = std::filesystem::path(std::getenv("TEST_TMPDIR")) /
                     "fixture-quarantine.so";
    std::filesystem::copy_file(
        this->path, tmp, std::filesystem::copy_options::overwrite_existing);
    const auto path = tmp.string();
    Loader::InstanceOptions options;
    options.id = 2;
    std::mutex mutex;
    std::condition_variable condition;
    bool entered = false;
    bool exit_step = false;
    bool cancelled = false;
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 0, 32});
    options.hooks.host.notify = [&](HostEvent event) {
        if (event.code != "step")
            return;
        std::unique_lock<std::mutex> lock(mutex);
        entered = true;
        condition.notify_all();
        condition.wait(lock, [&] { return exit_step; });
    };
    options.hooks.host.cancel_all = [&](uint32_t id) {
        EXPECT_EQ(id, options.id);
        cancelled = true;
        return true;
    };
    std::shared_ptr<Lifecycle> instance;
    ASSERT_TRUE(loader.load(path, options, &instance).ok());
    const auto generation = instance->generation();
    auto worker = std::async(std::launch::async,
                             [&] { return instance->step(generation, {}); });
    {
        std::unique_lock<std::mutex> lock(mutex);
        EXPECT_TRUE(condition.wait_for(lock, 2s, [&] { return entered; }));
    }
    EXPECT_EQ(instance->step(generation, {}).status.code(), StatusCode::kState);
    EXPECT_EQ(loader.remove(2, 1ms).code(), StatusCode::kTimeout);
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(instance->state(), InstanceState::kFailed);
    EXPECT_TRUE(loader.collect().ok());
    EXPECT_TRUE(mapped(path));
    std::shared_ptr<Lifecycle> another;
    Loader::InstanceOptions another_options;
    another_options.id = 7;
    EXPECT_EQ(loader.load(path, another_options, &another).code(),
              StatusCode::kState);
    EXPECT_FALSE(another);
    {
        const std::lock_guard<std::mutex> lock(mutex);
        exit_step = true;
    }
    condition.notify_all();
    EXPECT_TRUE(worker.get().status.ok());
    EXPECT_EQ(instance->step(generation, {}).status.code(), StatusCode::kState);
    ASSERT_TRUE(loader.remove(2, 1s).ok());
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.quarantined(), 1);
    EXPECT_EQ(catalog.snapshot()->paths.at(path).quarantine_reason,
              kPluginThreads);
}

TEST_F(PluginTest, SharedHandlesRespectLastReferenceAndGrace) {
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 12, 32});
    Loader::InstanceOptions options;
    options.id = 3;
    std::shared_ptr<Lifecycle> first;
    std::shared_ptr<Lifecycle> second;
    ASSERT_TRUE(loader.load(path, options, &first).ok());
    ++options.id;
    ASSERT_TRUE(loader.load(path, options, &second).ok());
    auto snapshot = catalog.snapshot();
    EXPECT_EQ(snapshot->paths.at(path).references, 2);
    EXPECT_EQ(loader.handle_count(), 1);
    ASSERT_TRUE(loader.remove(3, 1s).ok());
    EXPECT_FALSE(loader.next_deadline_ns());
    ASSERT_TRUE(loader.collect().ok());
    ASSERT_TRUE(loader.remove(4, 1s).ok());
    EXPECT_EQ(loader.next_deadline_ns(), clock.NowNs() + 12000000);
    clock.Advance(11999999);
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.handle_count(), 1);
    clock.Advance(1);
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.handle_count(), 0);
    EXPECT_EQ(snapshot->paths.at(path).references, 2);
}

TEST(UnloadPolicyTest, AutoQuarantineStrictAndCloseFailure) {
    const UnloadPolicy automatic(UnloadMode::kAuto);
    const UnloadPolicy strict(UnloadMode::kStrict);
    const UnloadPolicy explicit_quarantine(UnloadMode::kQuarantine);
    UnloadFacts facts;
    EXPECT_EQ(automatic.decide(facts).action, UnloadAction::kWait);
    EXPECT_EQ(strict.decide(facts).action, UnloadAction::kClose);
    EXPECT_EQ(explicit_quarantine.decide(facts).reason, kExplicitQuarantine);
    facts.grace_elapsed = true;
    facts.callbacks_cancelled = false;
    facts.arenas_released = false;
    EXPECT_EQ(automatic.decide(facts).action, UnloadAction::kQuarantine);
    EXPECT_EQ(automatic.decide(facts).reason, kCallbacks | kArena);
    EXPECT_EQ(strict.decide(facts).action, UnloadAction::kFail);
    EXPECT_EQ(automatic.close_failed().action, UnloadAction::kQuarantine);
    EXPECT_EQ(strict.close_failed().action, UnloadAction::kFail);
}

TEST_F(PluginTest, StrictLoadUnloadThousandTimesReleasesAllHandlesAndSlabs) {
    // Use a unique physical file: a previous auto-quarantine test can
    // intentionally map its DSO.
    const auto temp = std::filesystem::path(std::getenv("TEST_TMPDIR")
                                                ? std::getenv("TEST_TMPDIR")
                                                : "/tmp") /
                      "illuminator-fixture-stress.so";
    std::filesystem::copy_file(
        path, temp, std::filesystem::copy_options::overwrite_existing);
    const auto stress_path = temp.string();
    Loader loader(catalog, clock, registry, pool,
                  {UnloadMode::kStrict, 5000, 32});
    Loader::InstanceOptions options;
    options.config = "\"sample\"";
    options.hooks.host.batch = [](data::BatchPool::Batch) {};
    options.hooks.host.notify = [](HostEvent) {};
    std::shared_ptr<Lifecycle> instance;
    for (size_t i = 0; i < 1000; ++i) {
        ASSERT_TRUE(loader.load(stress_path, options, &instance).ok()) << i;
        ASSERT_TRUE(instance->step(instance->generation(), {}).status.ok())
            << i;
        ASSERT_TRUE(loader.remove(options.id, 1s).ok()) << i;
        ASSERT_TRUE(loader.collect().ok()) << i;
        ASSERT_EQ(loader.handle_count(), 0) << i;
        ASSERT_EQ(pool.checked_out(), 0) << i;
        ASSERT_FALSE(mapped(stress_path)) << i;
    }
    std::filesystem::remove(temp);
}

TEST_F(PluginTest, RetainedArenasQuarantineAfterGraceAndRetryAfterRelease) {
    const auto temp = std::filesystem::path(std::getenv("TEST_TMPDIR")) /
                      "fixture-arena-leak.so";
    std::filesystem::copy_file(
        path, temp, std::filesystem::copy_options::overwrite_existing);
    std::vector<data::BatchPool::Batch> batches;
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 10, 32});
    Loader::InstanceOptions options;
    options.id = 12;
    options.config = "\"sample\"";
    options.hooks.host.batch = [&](data::BatchPool::Batch batch) {
        batches.push_back(std::move(batch));
    };
    std::shared_ptr<Lifecycle> instance;
    ASSERT_TRUE(loader.load(temp.string(), options, &instance).ok());
    ASSERT_TRUE(instance->step(instance->generation(), {}).status.ok());
    ASSERT_TRUE(loader.remove(12, 1s).ok());
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.quarantined(), 0u);
    EXPECT_TRUE(mapped(temp.string()));
    clock.Advance(10000000);
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.handle_count(), 1u);
    EXPECT_EQ(loader.quarantined(), 1u);
    EXPECT_EQ(loader.arena_leak_unloads(), 1u);
    const auto entry = catalog.snapshot()->paths.at(temp.string());
    EXPECT_EQ(entry.quarantine_reason, kArena);
    EXPECT_EQ(entry.reason, "quarantined: arena_leak");
    batches.clear();
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_FALSE(mapped(temp.string()));
    EXPECT_EQ(loader.handle_count(), 0u);
    EXPECT_EQ(loader.quarantined(), 0u);
    EXPECT_EQ(loader.arena_leak_unloads(),
              1u);  // Historical counter never resets.
    EXPECT_EQ(catalog.snapshot()->paths.at(temp.string()).quarantine_reason,
              0u);
    std::filesystem::remove(temp);
}

TEST_F(PluginTest,
       ArenasReleasedDuringGraceAllowCloseWithLifecycleHandleRetained) {
    std::vector<data::BatchPool::Batch> batches;
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 10, 32});
    Loader::InstanceOptions options;
    options.id = 13;
    options.config = "\"sample\"";
    options.hooks.host.batch = [&](data::BatchPool::Batch batch) {
        batches.push_back(std::move(batch));
    };
    std::shared_ptr<Lifecycle> instance;
    ASSERT_TRUE(loader.load(path, options, &instance).ok());
    ASSERT_TRUE(instance->step(instance->generation(), {}).status.ok());
    ASSERT_TRUE(loader.remove(13, 1s).ok());
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_TRUE(mapped(path));
    batches.clear();
    clock.Advance(10000000);
    ASSERT_TRUE(loader.collect().ok());
    EXPECT_EQ(loader.handle_count(), 0u);
    EXPECT_EQ(loader.arena_leak_unloads(), 0u);
    EXPECT_FALSE(mapped(path));
    EXPECT_EQ(instance->state(), InstanceState::kStopped);
}

TEST_F(PluginTest, FailedCancellationRetainsNativeAndCanBeRetried) {
    Loader loader(catalog, clock, registry, pool, {UnloadMode::kAuto, 0, 32});
    bool barrier = false;
    Loader::InstanceOptions options;
    options.id = 99;
    options.hooks.host.cancel_all = [&](uint32_t) { return barrier; };
    std::shared_ptr<Lifecycle> life;
    ASSERT_TRUE(loader.load(path, options, &life).ok());
    EXPECT_TRUE(loader.has_instance(99));
    EXPECT_FALSE(loader.remove(99, 100ms).ok());
    EXPECT_TRUE(loader.has_instance(99));
    EXPECT_EQ(life->state(), InstanceState::kFailed);
    barrier = true;
    EXPECT_TRUE(loader.remove(99, 100ms).ok());
    EXPECT_FALSE(loader.has_instance(99));
    EXPECT_TRUE(loader.collect().ok());
}

}  // namespace
}  // namespace illuminator::plugin
