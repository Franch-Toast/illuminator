// ProcessCpuSource 单元测试：首轮基线、CPU% 增量、过滤/top-N/threshold、
// 稳定身份与未实现选项的显式报错。

#include "collectors/process_cpu/process_cpu_source.h"

#include <chrono>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "core/testing/fake_proc_fs.h"
#include "core/testing/fixtures.h"
#include "core/testing/manual_clock.h"

namespace illuminator {
namespace {

const char* kOtherStatBefore =
    "7 (other) R 1 7 7 0 -1 4194560 10 0 0 0 10 5 0 0 20 0 2 0 111 1000 100 "
    "0\n";
const char* kOtherStatAfter =
    "7 (other) R 1 7 7 0 -1 4194560 10 0 0 0 20 10 0 0 20 0 2 0 111 1000 100 "
    "0\n";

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
    return -1.0;
}

std::string LabelValue(const Record& record, const char* key) {
    for (const auto& label : record.labels) {
        if (label.key == key)
            return std::string(label.value);
    }
    return {};
}

class ProcessCpuSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fs_ = std::make_shared<testing::FakeProcFs>();
        fs_->SetDir("/proc", {"1", "7", "4242", "net", "self"});
        fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStat);
        fs_->SetFile("/proc/7/stat", kOtherStatBefore);
        source_ = std::make_shared<ProcessCpuSource>(
            fs_, [this] { return clock_.Now(); }, /*clock_ticks=*/100,
            /*page_size=*/4096);
    }

    std::shared_ptr<testing::FakeProcFs> fs_;
    testing::ManualClock clock_;
    std::shared_ptr<ProcessCpuSource> source_;
};

TEST_F(ProcessCpuSourceTest, FirstCollectBuildsBaseline) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
}

TEST_F(ProcessCpuSourceTest, ComputesDeltaPercentAndMemory) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Collect().ok());

    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));  // tick budget = 100

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const DataBatch& batch = *result.value();
    ASSERT_EQ(batch.records().size(), 2u);

    const Record* main = nullptr;
    const Record* other = nullptr;
    for (const auto& record : batch.records()) {
        if (LabelValue(record, "pid") == "4242")
            main = &record;
        if (LabelValue(record, "pid") == "7")
            other = &record;
    }
    ASSERT_NE(main, nullptr);
    ASSERT_NE(other, nullptr);

    // 4242: Δuser=40, Δstime=10 -> 50%；fixture rss=4096 页。
    EXPECT_DOUBLE_EQ(FieldDouble(*main, "cpu_percent"), 50.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*main, "user_percent"), 40.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*main, "system_percent"), 10.0);
    EXPECT_DOUBLE_EQ(FieldDouble(*main, "rss_bytes"), 4096.0 * 4096.0);
    EXPECT_EQ(LabelValue(*main, "comm"), "my worker");
    EXPECT_EQ(LabelValue(*main, "start_time"), "987654");

    // 7: Δtotal=15 -> 15%
    EXPECT_DOUBLE_EQ(FieldDouble(*other, "cpu_percent"), 15.0);
}

TEST_F(ProcessCpuSourceTest, TopNLimitsByCpuPercent) {
    ConfigValue config;
    config.Set("top_n", 1);
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(LabelValue(result.value()->records().front(), "pid"), "4242");
}

TEST_F(ProcessCpuSourceTest, ThresholdFiltersLowUsage) {
    ConfigValue config;
    config.Set("threshold_percent", "20");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(LabelValue(result.value()->records().front(), "pid"), "4242");
}

TEST_F(ProcessCpuSourceTest, TargetCommFilter) {
    ConfigValue config;
    config.Set("target_comms._size", "1");
    config.Set("target_comms.0", "other");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(LabelValue(result.value()->records().front(), "comm"), "other");
}

TEST_F(ProcessCpuSourceTest, TargetPidFilter) {
    ConfigValue config;
    config.Set("target_pids._size", "1");
    config.Set("target_pids.0", "4242");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(LabelValue(result.value()->records().front(), "pid"), "4242");
}

TEST_F(ProcessCpuSourceTest, NewProcessAppearsOnlyAfterNextBaseline) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Collect().ok());

    fs_->SetDir("/proc", {"7", "4242", "9000"});
    fs_->SetFile("/proc/9000/stat",
                 "9000 (new) R 1 9000 9000 0 -1 0 0 0 0 0 50 50 0 0 20 0 1 0 5 "
                 "100 10 0\n");
    fs_->SetFile("/proc/4242/stat", testing::fixtures::kProcPidStatLater);
    fs_->SetFile("/proc/7/stat", kOtherStatAfter);
    clock_.Advance(std::chrono::seconds(1));

    auto first = source_->Collect();
    ASSERT_TRUE(first.ok());
    for (const auto& record : first.value()->records()) {
        EXPECT_NE(LabelValue(record, "pid"), "9000");
    }

    clock_.Advance(std::chrono::seconds(1));
    auto second = source_->Collect();
    ASSERT_TRUE(second.ok());
    bool found = false;
    for (const auto& record : second.value()->records()) {
        if (LabelValue(record, "pid") == "9000")
            found = true;
    }
    EXPECT_TRUE(found);
}

TEST_F(ProcessCpuSourceTest, IncludeThreadsIsExplicitlyUnimplemented) {
    ConfigValue config;
    config.Set("include_threads", "true");
    EXPECT_EQ(source_->Init(config).code(), StatusCode::kUnimplemented);
}

TEST_F(ProcessCpuSourceTest, RejectsInvalidTargetPid) {
    ConfigValue config;
    config.Set("target_pids._size", "1");
    config.Set("target_pids.0", "abc");
    EXPECT_EQ(source_->Init(config).code(), StatusCode::kInvalidArgument);
}

TEST_F(ProcessCpuSourceTest, PauseReturnsEmpty) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Pause().ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
}

}  // namespace
}  // namespace illuminator
