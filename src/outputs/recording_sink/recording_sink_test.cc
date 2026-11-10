// 录制资源回归：同一毫秒创建多个实例不能覆盖文件，非法配置必须失败。
#include <gtest/gtest.h>
#include <filesystem>
#include "outputs/recording_sink/recording_sink.h"
namespace illuminator {
TEST(RecordingSinkTest, ConcurrentSessionsUseDistinctFilesAndKeepBatches) {
    const auto dir =
        std::filesystem::temp_directory_path() /
        ("il-recording-" + std::to_string(TimestampToNanos(NowTimestamp())));
    ConfigValue config;
    config.Set("output_dir", dir.string());
    config.Set("auto_start", "true");
    RecordingSink first, second;
    ASSERT_TRUE(first.Init(config).ok());
    ASSERT_TRUE(second.Init(config).ok());
    ASSERT_TRUE(first.Start().ok());
    ASSERT_TRUE(second.Start().ok());
    EXPECT_NE(first.GetSession().file_path, second.GetSession().file_path);
    auto b = std::make_shared<DataBatch>();
    b->AddRecord();
    ASSERT_TRUE(first.Write(b).ok());
    ASSERT_TRUE(second.Write(b).ok());
    ASSERT_TRUE(first.Stop().ok());
    ASSERT_TRUE(second.Stop().ok());
    EXPECT_EQ(first.GetSession().batches_written, 1u);
    EXPECT_EQ(second.GetSession().batches_written, 1u);
    EXPECT_GT(std::filesystem::file_size(first.GetSession().file_path), 0u);
    EXPECT_GT(std::filesystem::file_size(second.GetSession().file_path), 0u);
    std::filesystem::remove_all(dir);
}
TEST(RecordingSinkTest, RejectsMisspelledSettingsAndInvalidLimits) {
    RecordingSink sink;
    ConfigValue c;
    c.Set("ouput_dir", "/tmp");
    EXPECT_FALSE(sink.Init(c).ok());
    c = {};
    c.Set("max_file_mb", -1);
    EXPECT_FALSE(sink.Init(c).ok());
}
}  // namespace illuminator
