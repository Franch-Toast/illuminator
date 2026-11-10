// SystemMemorySource 单元测试：meminfo 解析、字节换算、配置过滤与暂停。

#include "collectors/system_memory/system_memory_source.h"

#include <memory>

#include <gtest/gtest.h>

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

uint64_t FieldUint(const Record& record, const char* key) {
    const FieldValue* value = FindField(record, key);
    if (value == nullptr)
        return 0;
    if (const auto* u = std::get_if<uint64_t>(value))
        return *u;
    if (const auto* i = std::get_if<int64_t>(value)) {
        return *i > 0 ? static_cast<uint64_t>(*i) : 0;
    }
    return 0;
}

double FieldDouble(const Record& record, const char* key) {
    const FieldValue* value = FindField(record, key);
    if (value == nullptr)
        return -1.0;
    if (const auto* d = std::get_if<double>(value))
        return *d;
    return -1.0;
}

class SystemMemorySourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fs_ = std::make_shared<testing::FakeProcFs>();
        fs_->SetFile("/proc/meminfo", testing::fixtures::kProcMeminfo);
        source_ = std::make_shared<SystemMemorySource>(fs_);
        ASSERT_TRUE(source_->Init(ConfigValue{}).ok());
    }

    std::shared_ptr<testing::FakeProcFs> fs_;
    std::shared_ptr<SystemMemorySource> source_;
};

TEST_F(SystemMemorySourceTest, EmitsByteFieldsOnFirstCollect) {
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const DataBatch& batch = *result.value();
    ASSERT_EQ(batch.records().size(), 1u);
    const Record& record = batch.records().front();
    EXPECT_EQ(FieldUint(record, "total_bytes"), 8000000ULL * 1024ULL);
    EXPECT_EQ(FieldUint(record, "free_bytes"), 1200000ULL * 1024ULL);
    EXPECT_EQ(FieldUint(record, "available_bytes"), 3200000ULL * 1024ULL);
    EXPECT_EQ(FieldUint(record, "used_bytes"),
              (8000000ULL - 3200000ULL) * 1024ULL);
    EXPECT_NEAR(FieldDouble(record, "used_percent"), 60.0, 1e-9);
    EXPECT_EQ(FieldUint(record, "cached_bytes"), 1500000ULL * 1024ULL);
    EXPECT_EQ(FieldUint(record, "swap_total_bytes"), 2000000ULL * 1024ULL);
}

TEST_F(SystemMemorySourceTest, ReconfigureCanDropSwapAndCached) {
    ConfigValue config;
    config.Set("include_swap", "false");
    config.Set("include_cached", "false");
    ASSERT_TRUE(source_->Reconfigure(config).ok());

    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    const Record& record = result.value()->records().front();
    EXPECT_EQ(FindField(record, "swap_total_bytes"), nullptr);
    EXPECT_EQ(FindField(record, "swap_free_bytes"), nullptr);
    EXPECT_EQ(FindField(record, "cached_bytes"), nullptr);
    EXPECT_EQ(FindField(record, "buffers_bytes"), nullptr);
}

TEST_F(SystemMemorySourceTest, PauseReturnsEmptyBatch) {
    ASSERT_TRUE(source_->Pause().ok());
    auto result = source_->Collect();
    ASSERT_TRUE(result.ok());
    EXPECT_TRUE(result.value()->Empty());
}

TEST_F(SystemMemorySourceTest, MissingMeminfoIsUnavailable) {
    fs_->RemoveFile("/proc/meminfo");
    auto result = source_->Collect();
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), StatusCode::kUnavailable);
}

TEST_F(SystemMemorySourceTest, RejectsUnknownConfigKey) {
    ConfigValue config;
    config.Set("cgroup", "true");
    EXPECT_EQ(source_->Reconfigure(config).code(),
              StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace illuminator
