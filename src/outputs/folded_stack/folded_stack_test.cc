// FoldedStackSink 单元测试：折叠格式、聚合、排序/过滤、栈顺序与文件输出。

#include "outputs/folded_stack/folded_stack_sink.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

#include <gtest/gtest.h>

namespace illuminator {
namespace {

std::string TempPath(const std::string& name) {
    auto dir = std::filesystem::temp_directory_path() /
               ("illuminator_folded_" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    return (dir / name).string();
}

std::shared_ptr<DataBatch> BatchWithSample(const std::string& comm,
                                           const std::vector<std::string>& user,
                                           uint64_t count) {
    auto batch = std::make_shared<DataBatch>(DataBatch::Type::kProfile);
    StackSample& sample = batch->AddStackSample();
    sample.comm = batch->InternString(comm);
    sample.count = count;
    for (const auto& name : user) {
        StackFrame frame;
        frame.function_name = batch->InternString(name);
        sample.user_stack.push_back(frame);
    }
    return batch;
}

std::vector<std::string> ReadLines(const std::string& path) {
    std::ifstream file(path);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line))
        lines.push_back(line);
    return lines;
}

class FoldedStackSinkTest : public ::testing::Test {
   protected:
    void SetUp() override { output_ = TempPath("out.folded"); }
    void TearDown() override {
        std::filesystem::remove_all(
            std::filesystem::path(output_).parent_path());
    }

    FoldedStackSink MakeSink(const ConfigValue& extra = ConfigValue{}) {
        FoldedStackSink sink;
        ConfigValue config;
        config.Set("output", output_);
        config.Set("sort", "false");
        for (const auto& [key, value] : extra.Raw()) {
            config.Set(key, value);
        }
        EXPECT_TRUE(sink.Init(config).ok());
        return sink;
    }

    std::string output_;
};

TEST_F(FoldedStackSinkTest, WritesFoldedStacksAndAggregatesDuplicates) {
    FoldedStackSink sink = MakeSink();
    ASSERT_TRUE(sink.Start().ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"root", "worker"}, 2)).ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"root", "worker"}, 3)).ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"root", "idle"}, 4)).ok());
    ASSERT_TRUE(sink.Stop().ok());

    auto lines = ReadLines(output_);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "app;root;worker 5");
    EXPECT_EQ(lines[1], "app;root;idle 4");
}

TEST_F(FoldedStackSinkTest, LeafFirstOrderReversesFrames) {
    ConfigValue extra;
    extra.Set("stack_order", "leaf_first");
    FoldedStackSink sink = MakeSink(extra);
    ASSERT_TRUE(sink.Start().ok());
    ASSERT_TRUE(
        sink.Write(BatchWithSample("app", {"root", "mid", "leaf"}, 1)).ok());
    ASSERT_TRUE(sink.Stop().ok());
    auto lines = ReadLines(output_);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "app;leaf;mid;root 1");
}

TEST_F(FoldedStackSinkTest, MinCountFiltersRareStacks) {
    ConfigValue extra;
    extra.Set("min_count", 5);
    FoldedStackSink sink = MakeSink(extra);
    ASSERT_TRUE(sink.Start().ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"a"}, 4)).ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"b"}, 5)).ok());
    ASSERT_TRUE(sink.Stop().ok());
    auto lines = ReadLines(output_);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "app;b 5");
}

TEST_F(FoldedStackSinkTest, UsesAddressWhenUnsymbolized) {
    FoldedStackSink sink = MakeSink();
    ASSERT_TRUE(sink.Start().ok());
    auto batch = std::make_shared<DataBatch>(DataBatch::Type::kProfile);
    StackSample& sample = batch->AddStackSample();
    sample.comm = batch->InternString("app");
    StackFrame frame;
    frame.address = 0x1234;
    sample.user_stack.push_back(frame);
    ASSERT_TRUE(sink.Write(batch).ok());
    ASSERT_TRUE(sink.Stop().ok());
    auto lines = ReadLines(output_);
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "app;0x1234 1");
}

TEST_F(FoldedStackSinkTest, SortsByCountDescendingByDefault) {
    FoldedStackSink sink;
    ConfigValue config;
    config.Set("output", output_);
    ASSERT_TRUE(sink.Init(config).ok());
    ASSERT_TRUE(sink.Start().ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"low"}, 1)).ok());
    ASSERT_TRUE(sink.Write(BatchWithSample("app", {"high"}, 9)).ok());
    ASSERT_TRUE(sink.Stop().ok());
    auto lines = ReadLines(output_);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "app;high 9");
}

TEST_F(FoldedStackSinkTest, RejectsInvalidConfig) {
    FoldedStackSink sink;
    ConfigValue config;
    config.Set("stack_order", "sideways");
    EXPECT_EQ(sink.Init(config).code(), StatusCode::kInvalidArgument);

    ConfigValue unknown;
    unknown.Set("format", "svg");
    EXPECT_EQ(sink.Init(unknown).code(), StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace illuminator
