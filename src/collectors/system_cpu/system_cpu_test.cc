// SystemCpuSource 单元测试：fixture 解析、首轮基线、增量百分比、配置校验。

#include "collectors/system_cpu/system_cpu_source.h"

#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "core/common/proc_fs.h"
#include "core/testing/fake_proc_fs.h"
#include "core/testing/fixtures.h"

namespace illuminator {
namespace {

const FieldValue* FindField(const Record& record, const char* key) {
    for (const auto& [name, value] : record.fields) {
        if (name == key)
            return &value;
    }
    return nullptr;
}

double FieldDouble(const Record& record, const char* key) {
    const FieldValue* value = FindField(record, key);
    if (value == nullptr)
        return -1.0;
    if (const auto* d = std::get_if<double>(value))
        return *d;
    if (const auto* u = std::get_if<uint64_t>(value)) {
        return static_cast<double>(*u);
    }
    if (const auto* i = std::get_if<int64_t>(value)) {
        return static_cast<double>(*i);
    }
    return -1.0;
}

std::string LabelValue(const Record& record, const char* key) {
    for (const auto& label : record.labels) {
        if (label.key == key)
            return std::string(label.value);
    }
    return {};
}

const Record* FindCpu(const DataBatch& batch, const std::string& cpu) {
    for (const auto& record : batch.records()) {
        if (LabelValue(record, "cpu") == cpu)
            return &record;
    }
    return nullptr;
}

class SystemCpuSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fs_ = std::make_shared<testing::FakeProcFs>();
        fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpus);
        fs_->SetFile("/proc/loadavg", "0.50 0.40 0.30 1/100 4242\n");
        source_ = std::make_shared<SystemCpuSource>(fs_);
        ConfigValue config;
        config.Set("interval_ms", 500);
        ASSERT_TRUE(source_->Init(config).ok());
    }

    std::shared_ptr<testing::FakeProcFs> fs_;
    std::shared_ptr<SystemCpuSource> source_;
};

TEST_F(SystemCpuSourceTest, FirstCollectOnlyBuildsBaseline) {
    auto batch = source_->Collect();
    ASSERT_TRUE(batch.ok());
    EXPECT_TRUE(batch.value()->Empty());
    EXPECT_EQ(source_->IntervalMs(), 500u);
}

TEST_F(SystemCpuSourceTest, RestartAfterStopEnablesCollectionAndRebaselines) {
    for (int run = 0; run < 2; ++run) {
        fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpus);
        ASSERT_TRUE(source_->Start().ok());
        EXPECT_FALSE(source_->IsPaused());
        auto baseline = source_->Collect();
        ASSERT_TRUE(baseline.ok());
        EXPECT_TRUE((*baseline)->Empty());
        fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpusLater);
        auto delta = source_->Collect();
        ASSERT_TRUE(delta.ok());
        EXPECT_FALSE((*delta)->Empty());
        ASSERT_TRUE(source_->Pause().ok());
        ASSERT_TRUE(source_->Stop().ok());
    }
}

TEST_F(SystemCpuSourceTest, ComputesDeltasForTotalAndPerCore) {
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpusLater);

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const DataBatch& batch = *result.value();
    ASSERT_EQ(batch.records().size(), 3u);  // cpu + cpu0 + cpu1

    const Record* total = FindCpu(batch, "cpu");
    ASSERT_NE(total, nullptr);
    // 总计行：Δuser=100, Δsystem=50, Δidle=600, Δiowait=5, 总 Δ=755。
    EXPECT_NEAR(FieldDouble(*total, "user_pct"), 13.245033, 1e-6);
    EXPECT_NEAR(FieldDouble(*total, "system_pct"), 6.622517, 1e-6);
    EXPECT_NEAR(FieldDouble(*total, "idle_pct"), 79.470199, 1e-6);
    EXPECT_NEAR(FieldDouble(*total, "busy_pct"), 19.867550, 1e-6);
    EXPECT_DOUBLE_EQ(FieldDouble(*total, "load1"), 0.5);

    const Record* cpu0 = FindCpu(batch, "cpu0");
    ASSERT_NE(cpu0, nullptr);
    EXPECT_NEAR(FieldDouble(*cpu0, "user_pct"), 50.0 * 100.0 / 377.0, 1e-6);
    EXPECT_NEAR(FieldDouble(*cpu0, "idle_pct"), 300.0 * 100.0 / 377.0, 1e-6);
}

TEST_F(SystemCpuSourceTest, PerCpuFalseOutputsOnlyTotal) {
    ConfigValue config;
    config.Set("per_cpu", "false");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpusLater);

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(LabelValue(result.value()->records().front(), "cpu"), "cpu");
}

TEST_F(SystemCpuSourceTest, FrequencyIsOptional) {
    fs_->SetFile("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq",
                 "2400000\n");
    ConfigValue config;
    config.Set("include_frequency", "true");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/stat", testing::fixtures::kProcStatTwoCpusLater);

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const Record* cpu0 = FindCpu(*result.value(), "cpu0");
    ASSERT_NE(cpu0, nullptr);
    EXPECT_DOUBLE_EQ(FieldDouble(*cpu0, "frequency_mhz"), 2400.0);
    const Record* cpu1 = FindCpu(*result.value(), "cpu1");
    ASSERT_NE(cpu1, nullptr);
    EXPECT_EQ(FindField(*cpu1, "frequency_mhz"), nullptr);
}

TEST_F(SystemCpuSourceTest, PauseStopsCollection) {
    ASSERT_TRUE(source_->Pause().ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
    ASSERT_TRUE(source_->Resume().ok());
    EXPECT_FALSE(source_->IsPaused());
}

TEST_F(SystemCpuSourceTest, RejectsUnknownAndInvalidConfig) {
    SystemCpuSource source;
    ConfigValue unknown;
    unknown.Set("unknown_key", "1");
    EXPECT_EQ(source.Init(unknown).code(), StatusCode::kInvalidArgument);

    ConfigValue bad_interval;
    bad_interval.Set("interval_ms", 10);
    EXPECT_EQ(source.Init(bad_interval).code(), StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace illuminator
