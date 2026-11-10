// SystemDiskSource 单元测试：首轮基线、速率/IOPS/util 计算、分区与过滤器。

#include "collectors/system_disk/system_disk_source.h"

#include <chrono>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "core/testing/fake_proc_fs.h"
#include "core/testing/fixtures.h"
#include "core/testing/manual_clock.h"

namespace illuminator {
namespace {

const char* kDiskstatsLater =
    "   8       0 sda 1100 20 50000 600 2200 30 100000 1000 1 1600 1800 0 0 0 "
    "0\n"
    "   8       1 sda1 990 10 45000 550 2100 20 90000 950 1 1500 1700 0 0 0 0\n"
    " 259       0 nvme0n1 5000 0 200000 300 6000 0 240000 700 0 900 1000 0 0 0 "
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

std::string DeviceLabel(const Record& record) {
    for (const auto& label : record.labels) {
        if (label.key == "device")
            return std::string(label.value);
    }
    return {};
}

class SystemDiskSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fs_ = std::make_shared<testing::FakeProcFs>();
        fs_->SetFile("/proc/diskstats", testing::fixtures::kProcDiskstats);
        source_ = std::make_shared<SystemDiskSource>(
            fs_, [this] { return clock_.Now(); });
    }

    std::shared_ptr<testing::FakeProcFs> fs_;
    testing::ManualClock clock_;
    std::shared_ptr<SystemDiskSource> source_;
};

TEST_F(SystemDiskSourceTest, FirstCollectOnlyBuildsBaseline) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
}

TEST_F(SystemDiskSourceTest, ComputesRatesAndUtilization) {
    ConfigValue config;
    config.Set("devices._size", "1");
    config.Set("devices.0", "sda");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());

    fs_->SetFile("/proc/diskstats", kDiskstatsLater);
    clock_.Advance(std::chrono::seconds(2));
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const DataBatch& batch = *result.value();
    ASSERT_EQ(batch.records().size(), 1u);
    const Record& record = batch.records().front();
    EXPECT_EQ(DeviceLabel(record), "sda");

    // Δreads=100, Δwrites=200, Δsectors_read=10000, Δsectors_written=20000,
    // Δio_ms=400，窗口 2s。
    EXPECT_DOUBLE_EQ(FieldDouble(record, "iops"), 150.0);
    EXPECT_DOUBLE_EQ(FieldDouble(record, "read_bytes_per_sec"), 2560000.0);
    EXPECT_DOUBLE_EQ(FieldDouble(record, "write_bytes_per_sec"), 5120000.0);
    EXPECT_DOUBLE_EQ(FieldDouble(record, "io_util_percent"), 20.0);
    EXPECT_DOUBLE_EQ(FieldDouble(record, "in_flight"), 1.0);
}

TEST_F(SystemDiskSourceTest, ExcludesPartitionsByDefault) {
    ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/diskstats", kDiskstatsLater);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    // 默认排除 sda1，保留 sda 与 nvme0n1。
    ASSERT_EQ(result.value()->records().size(), 2u);
    for (const auto& record : result.value()->records()) {
        EXPECT_NE(DeviceLabel(record), "sda1");
    }
}

TEST_F(SystemDiskSourceTest, CanIncludePartitions) {
    ConfigValue config;
    config.Set("include_partitions", "true");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/diskstats", kDiskstatsLater);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value()->records().size(), 3u);
}

TEST_F(SystemDiskSourceTest, ExcludeFilterWins) {
    ConfigValue config;
    config.Set("exclude._size", "1");
    config.Set("exclude.0", "nvme0n1");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/diskstats", kDiskstatsLater);
    clock_.Advance(std::chrono::seconds(1));

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    EXPECT_EQ(DeviceLabel(result.value()->records().front()), "sda");
}

TEST_F(SystemDiskSourceTest, NoElapsedTimeEmitsCountersButNoRates) {
    ConfigValue config;
    config.Set("devices._size", "1");
    config.Set("devices.0", "sda");
    ASSERT_TRUE(source_->Init(config).ok());
    ASSERT_TRUE(source_->Collect().ok());
    fs_->SetFile("/proc/diskstats", kDiskstatsLater);

    auto result = source_->Collect();  // 时钟未推进
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value()->records().size(), 1u);
    const Record& record = result.value()->records().front();
    EXPECT_EQ(FindField(record, "read_bytes_per_sec"), nullptr);
    EXPECT_DOUBLE_EQ(FieldDouble(record, "reads"), 1100.0);
}

}  // namespace
}  // namespace illuminator
