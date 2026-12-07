#include "src/abi/il_plugin.h"

#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

il_str Str(const std::string& s) {
    return {s.data(), s.size()};
}
std::string Text(il_str s) {
    return {s.data, s.len};
}
il_status Failure() {
    return {IL_ERR_BACKPRESSURE, {"full", 4}};
}

struct Sample {
    std::string metric;
    std::map<std::string, std::string> labels;
    uint8_t type;
    uint64_t ts = 0;
    uint64_t counter = 0;
    double gauge = 0;
};

// Minimal ABI host with a manual monotonic clock and captured typed samples.
// Runtime libraries remain outside the plugin's dependency closure.
struct Host {
    il_host_v1 api{};
    uint64_t now = 1000000000;
    bool active = false;
    int commits = 0, aborts = 0, notifications = 0;
    bool fail_begin = false, fail_series = false, fail_append = false,
         fail_commit = false;
    std::string code;
    std::map<uint32_t, Sample> series;
    std::vector<Sample> pending, samples;
    int batch_samples = 0;

    Host() {
        api.struct_size = sizeof(api);
        api.ctx = this;
        api.now_ns = [](void* ctx) { return static_cast<Host*>(ctx)->now; };
        api.batch_begin = [](void* ctx, void* instance, uint32_t bytes,
                             void** batch) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_NE(instance, nullptr);
            EXPECT_LE(bytes, 65536u);
            EXPECT_FALSE(h.active);
            if (h.fail_begin)
                return Failure();
            h.active = true;
            h.pending.clear();
            h.batch_samples = 0;
            *batch = ctx;
            return il_ok();
        };
        api.batch_series = [](void* ctx, void* batch, il_str metric,
                              const il_str* keys, const il_str* values,
                              uint32_t count, uint8_t type, uint32_t* id) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(ctx, batch);
            EXPECT_TRUE(h.active);
            if (h.fail_series)
                return Failure();
            Sample s{Text(metric), {}, type};
            for (uint32_t i = 0; i < count; ++i)
                s.labels[Text(keys[i])] = Text(values[i]);
            for (const auto& entry : h.series) {
                if (entry.second.metric == s.metric &&
                    entry.second.labels == s.labels) {
                    EXPECT_EQ(entry.second.type, type);
                    *id = entry.first;
                    return il_ok();
                }
            }
            *id = static_cast<uint32_t>(h.series.size() + 1);
            h.series[*id] = s;
            return il_ok();
        };
        api.batch_append_gauge = [](void* ctx, void* batch, uint32_t id,
                                    uint64_t ts, double value) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(ctx, batch);
            if (h.fail_append)
                return Failure();
            auto s = h.series.at(id);
            EXPECT_EQ(s.type, IL_TYPE_GAUGE);
            EXPECT_TRUE(std::isfinite(value));
            s.ts = ts;
            s.gauge = value;
            h.pending.push_back(s);
            EXPECT_LE(++h.batch_samples, 1024);
            return il_ok();
        };
        api.batch_append_counter = [](void* ctx, void* batch, uint32_t id,
                                      uint64_t ts, uint64_t value) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(ctx, batch);
            if (h.fail_append)
                return Failure();
            auto s = h.series.at(id);
            EXPECT_EQ(s.type, IL_TYPE_COUNTER);
            s.ts = ts;
            s.counter = value;
            h.pending.push_back(s);
            EXPECT_LE(++h.batch_samples, 1024);
            return il_ok();
        };
        api.batch_commit = [](void* ctx, void* batch) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(ctx, batch);
            EXPECT_TRUE(h.active);
            h.active = false;  // commit consumes the batch even on failure.
            if (h.fail_commit)
                return Failure();
            ++h.commits;
            h.samples.insert(h.samples.end(), h.pending.begin(),
                             h.pending.end());
            return il_ok();
        };
        api.batch_abort = [](void* ctx, void* batch) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(ctx, batch);
            EXPECT_TRUE(h.active);
            h.active = false;
            ++h.aborts;
        };
        api.notify = [](void* ctx, void*, int32_t severity, il_str code,
                        il_str) {
            auto& h = *static_cast<Host*>(ctx);
            EXPECT_EQ(severity, IL_SEV_WARN);
            ++h.notifications;
            h.code = Text(code);
        };
    }

    const Sample* Find(
        const std::string& metric,
        const std::map<std::string, std::string>& labels = {}) const {
        for (auto it = samples.rbegin(); it != samples.rend(); ++it)
            if (it->metric == metric && it->labels == labels)
                return &*it;
        return nullptr;
    }
};

class Plugin : public testing::Test {
   protected:
    void* library = nullptr;
    const il_plugin_v1* api = nullptr;
    void* instance = nullptr;
    Host host;
    std::string root;

    void SetUp() override {
        const char* dir = std::getenv("TEST_SRCDIR");
        const char* workspace = std::getenv("TEST_WORKSPACE");
        std::string base =
            dir ? std::string(dir) + "/" + workspace + "/" : "bazel-bin/";
        library = dlopen((base + "src/plugins/cpu_proc/cpu_proc.so").c_str(),
                         RTLD_NOW | RTLD_LOCAL);
        ASSERT_NE(library, nullptr) << dlerror();
        auto entry = reinterpret_cast<const il_plugin_v1* (*)()>(
            dlsym(library, "il_plugin_entry"));
        ASSERT_NE(entry, nullptr);
        api = entry();
        ASSERT_NE(api, nullptr);
        const char* tmp = std::getenv("TEST_TMPDIR");
        std::string pattern =
            std::string(tmp ? tmp : "/tmp") + "/cpu-proc-XXXXXX";
        std::vector<char> path(pattern.begin(), pattern.end());
        path.push_back(0);
        char* created = mkdtemp(path.data());
        ASSERT_NE(created, nullptr);
        root = created;
        Frame(0);
    }

    void TearDown() override {
        if (instance) {
            EXPECT_EQ(api->stop(instance, 100).code, IL_OK);
            api->destroy(instance);
        }
        if (library)
            dlclose(library);
        if (!root.empty()) {
            unlink((root + "/stat").c_str());
            unlink((root + "/loadavg").c_str());
            rmdir(root.c_str());
        }
    }

    std::string Config(const std::string& fields = "") const {
        return "{\"proc_root\":\"" + root + "\"" + fields + "}";
    }

    void Frame(int n, int cpus = 2) {
        std::ofstream stat(root + "/stat");
        auto cpu = [&](const std::string& name) {
            stat << name << ' ' << 100 + n * 20 << " 10 " << 50 + n * 10 << ' '
                 << 800 + n * 60 << ' ' << 20 + n * 10 << " 5 10 5 3 1\n";
        };
        cpu("cpu");
        for (int i = 0; i < cpus; ++i)
            cpu("cpu" + std::to_string(i));
        stat << "intr " << 1000 + n * 60 << " 1 2\nctxt " << 2000 + n * 200
             << "\nprocesses " << 100 + n * 10
             << "\nprocs_running 3\nprocs_blocked 0\n";
        std::ofstream(root + "/loadavg") << "1.50 0.75 0.20 3/100 42\n";
    }

    void Create(const std::string& fields = "") {
        const auto config = Config(fields);
        ASSERT_EQ(api->create(&host.api, Str(config), &instance).code, IL_OK);
        ASSERT_NE(instance, nullptr);
        ASSERT_EQ(api->configure(instance, Str(config), 1).code, IL_OK);
        ASSERT_EQ(api->configure(instance, Str(config), 0).code, IL_OK);
        ASSERT_EQ(api->start(instance).code, IL_OK);
    }

    il_status Step() {
        uint32_t flags = 123;
        auto result = api->step(instance, 300, &flags);
        EXPECT_EQ(flags, 0u);
        return result;
    }
};

#ifndef CPU_PROC_REAL_PROC_TEST

TEST_F(Plugin, DescriptorAndLifecycleConformance) {
    EXPECT_EQ(api->struct_size, sizeof(il_plugin_v1));
    EXPECT_EQ(api->abi_major, IL_ABI_MAJOR);
    EXPECT_EQ(api->kind, IL_KIND_SOURCE);
    EXPECT_EQ(api->capabilities, IL_CAP_PULL_STEP);
    EXPECT_EQ(Text(api->id), "cpu_proc");
    EXPECT_NE(Text(api->ui_schema_json).find("exclude_labels"),
              std::string::npos);
    EXPECT_NE(Text(api->metric_schema_json).find("per_second"),
              std::string::npos);
    Create();
    ASSERT_NE(instance, nullptr);
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.samples.size(), 3u);  // First frame only emits load gauges.
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "total"}}), nullptr);
    Frame(1);
    host.now += 2000000000;
    ASSERT_EQ(Step().code, IL_OK);
    ASSERT_NE(host.Find("cpu.usage", {{"cpu", "total"}}), nullptr);
    EXPECT_DOUBLE_EQ(host.Find("cpu.usage", {{"cpu", "total"}})->gauge, 30.0);
    ASSERT_NE(host.Find("cpu.usage", {{"cpu", "1"}}), nullptr);
    ASSERT_NE(host.Find("system.context_switch_rate"), nullptr);
    EXPECT_DOUBLE_EQ(host.Find("system.context_switch_rate")->gauge, 100.0);
    EXPECT_DOUBLE_EQ(host.Find("system.interrupt_rate")->gauge, 30.0);
    EXPECT_EQ(host.Find("system.forks")->counter, 110u);
    EXPECT_EQ(host.Find("cpu.jiffies", {{"cpu", "total"}, {"state", "user"}})
                  ->counter,
              120u);
    EXPECT_EQ(host.Find("cpu.jiffies", {{"cpu", "0"}, {"state", "user"}}),
              nullptr);
    EXPECT_EQ(api->pause(instance).code, IL_OK);
    EXPECT_EQ(Step().code, IL_ERR_STATE);
    EXPECT_EQ(api->start(instance).code, IL_OK);
    host.samples.clear();
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.samples.size(), 3u);  // Resume establishes a fresh baseline.
    EXPECT_EQ(api->stop(instance, 100).code, IL_OK);
    EXPECT_EQ(Step().code, IL_ERR_STATE);
    EXPECT_EQ(api->stop(instance, 100).code, IL_OK);
}

TEST_F(Plugin, ConfigValidationAndDryRunDoesNotChangeActiveConfiguration) {
    Create();
    ASSERT_EQ(api->pause(instance).code, IL_OK);
    for (const std::string fields :
         {",\"interval_ms\":99", ",\"interval_ms\":60001",
          ",\"interval_ms\":100.5", ",\"per_cpu\":1", ",\"raw_per_cpu\":null",
          ",\"unknown\":true", ",\"interval_ms\":100,\"interval_ms\":200"}) {
        auto config = Config(fields);
        EXPECT_EQ(api->configure(instance, Str(config), 1).code, IL_ERR_CONFIG)
            << config;
    }
    for (const std::string json :
         {"[]", "{", "{}x", "{\"per_cpu\":true,}", "{\"interval_ms\":0100}",
          "{\"proc_root\":\"\"}", "{\"proc_root\":\"/no/such/proc\"}",
          "{\"proc_root\":\"/proc\\u0000ignored\"}"})
        EXPECT_EQ(api->configure(instance, Str(json), 1).code, IL_ERR_CONFIG)
            << json;
    const auto dry = Config(",\"per_cpu\":false,\"interval_ms\":1e3");
    EXPECT_EQ(api->configure(instance, Str(dry), 1).code, IL_OK);
    ASSERT_EQ(api->start(instance).code, IL_OK);
    ASSERT_EQ(Step().code, IL_OK);
    Frame(1);
    host.now += 1000000000;
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_NE(host.Find("cpu.usage", {{"cpu", "0"}}), nullptr);
}

TEST_F(Plugin, ConfigSupportsEscapedPathsAndLengthDelimitedInput) {
    auto config = Config();
    config.replace(config.find(root), 1, "\\u002f");
    config += "not part of JSON";
    il_str input = {config.data(), config.size() - 16};
    ASSERT_EQ(api->create(&host.api, input, &instance).code, IL_OK);
}

TEST_F(Plugin, PerCpuRawIndependentOfUsageAndBatchesStayBounded) {
    Frame(0, 128);
    Create(",\"per_cpu\":false,\"raw_per_cpu\":true");
    ASSERT_EQ(Step().code, IL_OK);
    Frame(1, 128);
    host.now += 1000000000;
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "0"}}), nullptr);
    EXPECT_NE(host.Find("cpu.usage", {{"cpu", "total"}}), nullptr);
    EXPECT_NE(host.Find("cpu.jiffies", {{"cpu", "127"}, {"state", "user"}}),
              nullptr);
    EXPECT_GE(host.commits, 3);
    EXPECT_FALSE(host.active);
}

TEST_F(Plugin, ReadFailureNotifiesAndRecoversWithWarmup) {
    Create();
    ASSERT_EQ(Step().code, IL_OK);
    ASSERT_EQ(unlink((root + "/stat").c_str()), 0);
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.notifications, 1);
    EXPECT_EQ(host.code, "proc_read_failed");
    Frame(1);
    host.samples.clear();
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.samples.size(), 3u);
    std::ofstream(root + "/stat") << std::string(65536, 'x');
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.notifications, 2);
    std::ofstream(root + "/stat") << "corrupt stat\n";
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.notifications, 3);
    Frame(2);
    std::ofstream(root + "/loadavg") << "nan malformed load";
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.notifications, 4);
    host.samples.clear();
    Frame(3);
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.samples.size(), 3u);
}

TEST_F(Plugin, HotplugCpuRequiresItsOwnBaselineAndRetainsCpuId) {
    Frame(0, 1);
    Create();
    ASSERT_EQ(Step().code, IL_OK);
    Frame(1, 2);
    host.now += 1000000000;
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_NE(host.Find("cpu.usage", {{"cpu", "0"}}), nullptr);
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "1"}}), nullptr);
    Frame(2, 2);
    host.now += 1000000000;
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_NE(host.Find("cpu.usage", {{"cpu", "1"}}), nullptr);
    Frame(3, 1);
    host.now += 1000000000;
    host.samples.clear();
    ASSERT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "1"}}), nullptr);
}

TEST_F(Plugin, CounterResetMissingFieldsAndZeroDeltaAreTolerated) {
    Create();
    ASSERT_EQ(Step().code, IL_OK);
    host.samples.clear();
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "total"}}), nullptr);
    EXPECT_EQ(host.Find("system.context_switch_rate"), nullptr);
    Frame(-1);
    host.now += 1000000000;
    host.samples.clear();
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.Find("cpu.usage", {{"cpu", "total"}}), nullptr);
    EXPECT_EQ(host.Find("system.context_switch_rate"), nullptr);
    EXPECT_EQ(host.Find("system.interrupt_rate"), nullptr);
    std::ofstream(root + "/stat") << "cpu 1 2 3 4\n";
    host.samples.clear();
    EXPECT_EQ(Step().code, IL_OK);
    EXPECT_EQ(host.Find("system.procs_running"), nullptr);
    EXPECT_EQ(host.Find("system.context_switches"), nullptr);
    EXPECT_EQ(host.notifications, 0);
}

TEST_F(Plugin, BatchFailuresReturnStatusAndReleaseOwnership) {
    Create();
    host.fail_begin = true;
    EXPECT_EQ(Step().code, IL_ERR_BACKPRESSURE);
    EXPECT_FALSE(host.active);
    host.fail_begin = false;
    host.fail_series = true;
    EXPECT_EQ(Step().code, IL_ERR_BACKPRESSURE);
    EXPECT_EQ(host.aborts, 1);
    EXPECT_FALSE(host.active);
    host.fail_series = false;
    host.fail_append = true;
    EXPECT_EQ(Step().code, IL_ERR_BACKPRESSURE);
    EXPECT_EQ(host.aborts, 2);
    host.fail_append = false;
    host.fail_commit = true;
    EXPECT_EQ(Step().code, IL_ERR_BACKPRESSURE);
    EXPECT_FALSE(host.active);
    EXPECT_EQ(host.aborts, 2);
    host.fail_commit = false;
    EXPECT_EQ(Step().code, IL_OK);
}

TEST_F(Plugin, InvalidHostAndStateArgumentsAreRejected) {
    void* result = reinterpret_cast<void*>(1);
    EXPECT_EQ(api->create(nullptr, Str("{}"), &result).code,
              IL_ERR_INVALID_ARG);
    EXPECT_EQ(result, nullptr);
    EXPECT_EQ(api->create(&host.api, Str("{}"), nullptr).code,
              IL_ERR_INVALID_ARG);
    Create();
    EXPECT_EQ(api->start(instance).code, IL_ERR_STATE);
    EXPECT_EQ(api->configure(instance, Str("{}"), 0).code, IL_ERR_STATE);
    EXPECT_EQ(api->step(instance, 300, nullptr).code, IL_ERR_INVALID_ARG);
    EXPECT_EQ(api->pause(nullptr).code, IL_ERR_INVALID_ARG);
    EXPECT_EQ(api->stop(nullptr, 0).code, IL_ERR_INVALID_ARG);
    api->destroy(nullptr);
}

#else

TEST_F(Plugin, RealProcProducesAtLeastThreeCpuPointsInFiveSeconds) {
    const std::string config = "{\"proc_root\":\"/proc\",\"interval_ms\":1000}";
    ASSERT_EQ(api->create(&host.api, Str(config), &instance).code, IL_OK);
    ASSERT_EQ(api->configure(instance, Str(config), 1).code, IL_OK);
    ASSERT_EQ(api->start(instance).code, IL_OK);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i <= 5; ++i) {
        std::this_thread::sleep_until(start + std::chrono::seconds(i));
        host.now = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        ASSERT_EQ(Step().code, IL_OK);
    }
    int cpu_points = 0;
    for (const auto& sample : host.samples) {
        if (sample.metric == "cpu.usage" &&
            sample.labels.at("cpu") == "total") {
            ++cpu_points;
            EXPECT_GE(sample.gauge, 0);
            EXPECT_LE(sample.gauge, 100);
        }
    }
    EXPECT_GE(cpu_points, 3);
    EXPECT_EQ(host.notifications, 0);
    EXPECT_FALSE(api->capabilities & IL_CAP_NEEDS_ROOT);
}

#endif
}  // namespace
