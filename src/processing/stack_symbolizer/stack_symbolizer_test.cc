// StackSymbolizerProcessor 单元测试：用户/内核符号填充、缺失映射回退、
// 配置开关。通过注入 resolver 避免依赖真实进程与 ELF。

#include "processing/stack_symbolizer/stack_symbolizer_processor.h"

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace illuminator {
namespace {

std::shared_ptr<DataBatch> MakeProfileBatch() {
    auto batch = std::make_shared<DataBatch>(DataBatch::Type::kProfile);
    StackSample& sample = batch->AddStackSample();
    sample.pid = 42;
    StackFrame user_root;
    user_root.address = 0x1000;
    StackFrame user_leaf;
    user_leaf.address = 0x2000;
    sample.user_stack = {user_root, user_leaf};
    StackFrame kernel;
    kernel.address = 0xffff888000100000ULL;
    sample.kernel_stack = {kernel};
    return batch;
}

TEST(StackSymbolizerTest, ResolvesUserAndKernelFrames) {
    StackSymbolizerProcessor processor;
    ConfigValue config;
    config.Set("demangle", "false");
    ASSERT_TRUE(processor.Init(config).ok());

    processor.SetResolversForTest(
        [](uint32_t pid) {
            EXPECT_EQ(pid, 42u);
            ProcMapEntry entry;
            entry.start = 0x1000;
            entry.end = 0x3000;
            entry.offset = 0x100;
            entry.path = "/opt/app/libapp.so";
            return std::vector<ProcMapEntry>{entry};
        },
        [](const std::string& path, uint64_t offset) {
            if (path == "/opt/app/libapp.so" && offset == 0x100) {
                return std::string("app_main");
            }
            if (offset == 0x1100)
                return std::string("app_worker");
            return std::string();
        },
        [](uint64_t addr) {
            return addr == 0xffff888000100000ULL ? std::string("kfunc")
                                                 : std::string();
        });

    auto input = MakeProfileBatch();
    auto result = processor.Process(input);
    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.value(), input);
    const StackSample& sample = result.value()->stack_samples().front();
    ASSERT_EQ(sample.user_stack.size(), 2u);
    EXPECT_EQ(sample.user_stack[0].function_name, "app_main");
    EXPECT_EQ(sample.user_stack[0].module_name, "libapp.so");
    EXPECT_EQ(sample.user_stack[1].function_name, "app_worker");
    ASSERT_EQ(sample.kernel_stack.size(), 1u);
    EXPECT_EQ(sample.kernel_stack[0].function_name, "kfunc");
    EXPECT_EQ(sample.kernel_stack[0].module_name, "kernel");
}

TEST(StackSymbolizerTest, KeepsAddressWhenMappingMissing) {
    StackSymbolizerProcessor processor;
    ASSERT_TRUE(processor.Init(ConfigValue{}).ok());
    processor.SetResolversForTest(
        [](uint32_t) { return std::vector<ProcMapEntry>{}; },
        [](const std::string&, uint64_t) { return std::string("unused"); },
        [](uint64_t) { return std::string("unused"); });

    auto input = MakeProfileBatch();
    auto result = processor.Process(input);
    ASSERT_TRUE(result.ok());
    const StackSample& sample = result.value()->stack_samples().front();
    EXPECT_TRUE(sample.user_stack[0].function_name.empty());
    EXPECT_EQ(sample.user_stack[0].address, 0x1000u);
    // 内核 resolver 独立于用户 maps，仍然生效。
    EXPECT_EQ(sample.kernel_stack[0].function_name, "unused");
}

TEST(StackSymbolizerTest, CanDisableUserOrKernelResolution) {
    StackSymbolizerProcessor processor;
    ConfigValue config;
    config.Set("resolve_user", "false");
    config.Set("resolve_kernel", "false");
    ASSERT_TRUE(processor.Init(config).ok());
    processor.SetResolversForTest(
        [](uint32_t) {
            ADD_FAILURE() << "maps should not be queried";
            return std::vector<ProcMapEntry>{};
        },
        [](const std::string&, uint64_t) { return std::string("user"); },
        [](uint64_t) { return std::string("kernel"); });

    auto input = MakeProfileBatch();
    ASSERT_TRUE(processor.Process(input).ok());
    const StackSample& sample = input->stack_samples().front();
    EXPECT_TRUE(sample.user_stack[0].function_name.empty());
    EXPECT_TRUE(sample.kernel_stack[0].function_name.empty());
}

TEST(StackSymbolizerTest, RejectsUnknownConfigKey) {
    StackSymbolizerProcessor processor;
    ConfigValue config;
    config.Set("cache_ttl", 5);
    EXPECT_EQ(processor.Init(config).code(), StatusCode::kInvalidArgument);
}

}  // namespace
}  // namespace illuminator
