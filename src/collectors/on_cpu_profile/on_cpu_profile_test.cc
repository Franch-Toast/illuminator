// OnCpuProfileSource 非特权单元测试：配置校验、CheckSupport 透传、
// 累计计数差分、首轮基线、暂停/恢复与栈帧方向。使用 FakeBackend，
// 不 attach 任何 eBPF 探针。

#include "collectors/on_cpu_profile/on_cpu_profile_source.h"

#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace illuminator {
namespace {

class FakeOnCpuBackend : public OnCpuProfileBackend {
   public:
    Status CheckSupport() const override {
        return support_error_.ok() ? Status::Ok() : support_error_;
    }
    Status Start(const OnCpuProfileConfig& config) override {
        config_ = config;
        started_ = true;
        return Status::Ok();
    }
    Status Pause() override {
        paused_ = true;
        return Status::Ok();
    }
    Status Resume() override {
        paused_ = false;
        resumed_ = true;
        return Status::Ok();
    }
    Status Stop() override {
        started_ = false;
        return Status::Ok();
    }
    Status Snapshot(std::vector<OnCpuStackCount>* out) override {
        *out = snapshot;
        return Status::Ok();
    }

    Status support_error_ = Status::Ok();
    OnCpuProfileConfig config_;
    std::vector<OnCpuStackCount> snapshot;
    bool started_ = false;
    bool paused_ = false;
    bool resumed_ = false;
};

ConfigValue MakeConfig(uint32_t pid = 1234) {
    ConfigValue config;
    config.Set("sample_hz", 99);
    config.Set("target_pids._size", "1");
    config.Set("target_pids.0", std::to_string(pid));
    return config;
}

class OnCpuProfileSourceTest : public ::testing::Test {
   protected:
    void SetUp() override {
        backend_ = std::make_shared<FakeOnCpuBackend>();
        source_ = std::make_shared<OnCpuProfileSource>(backend_);
    }

    std::shared_ptr<FakeOnCpuBackend> backend_;
    std::shared_ptr<OnCpuProfileSource> source_;
};

TEST_F(OnCpuProfileSourceTest, PassesConfigToBackendAndStartsResumed) {
    ASSERT_TRUE(source_->Init(MakeConfig()).ok());
    ASSERT_TRUE(source_->Start().ok());
    EXPECT_TRUE(backend_->started_);
    EXPECT_TRUE(backend_->resumed_);
    EXPECT_EQ(backend_->config_.sample_hz, 99u);
    ASSERT_EQ(backend_->config_.target_pids.size(), 1u);
    EXPECT_EQ(backend_->config_.target_pids[0], 1234u);
}

TEST_F(OnCpuProfileSourceTest, RestartAfterStopEnablesCollection) {
    ASSERT_TRUE(source_->Init(MakeConfig()).ok());
    OnCpuStackCount record;
    record.pid = 1234;
    record.user_addresses = {0x100};
    for (int run = 0; run < 2; ++run) {
        ASSERT_TRUE(source_->Start().ok());
        record.count = 10;
        backend_->snapshot = {record};
        auto baseline = source_->Collect();
        ASSERT_TRUE(baseline.ok());
        EXPECT_TRUE((*baseline)->Empty());
        record.count = 15;
        backend_->snapshot = {record};
        auto delta = source_->Collect();
        ASSERT_TRUE(delta.ok());
        EXPECT_FALSE((*delta)->Empty());
        ASSERT_TRUE(source_->Pause().ok());
        ASSERT_TRUE(source_->Stop().ok());
    }
}

TEST_F(OnCpuProfileSourceTest, FirstCollectIsBaselineThenDeltas) {
    ASSERT_TRUE(source_->Init(MakeConfig()).ok());
    ASSERT_TRUE(source_->Start().ok());

    OnCpuStackCount record;
    record.pid = 1234;
    record.tid = 1235;
    record.comm = "worker";
    record.kernel_stack_id = 7;
    record.user_stack_id = 9;
    record.user_addresses = {0x300, 0x200, 0x100};  // leaf → root
    record.count = 100;
    backend_->snapshot = {record};

    auto first = source_->Collect();
    ASSERT_TRUE(first.ok());
    EXPECT_TRUE(first.value()->Empty());

    record.count = 150;
    backend_->snapshot = {record};
    auto second = source_->Collect();
    ASSERT_TRUE(second.ok());
    const DataBatch& batch = *second.value();
    ASSERT_EQ(batch.stack_samples().size(), 1u);
    const StackSample& sample = batch.stack_samples().front();
    EXPECT_EQ(sample.pid, 1234u);
    EXPECT_EQ(sample.tid, 1235u);
    EXPECT_EQ(sample.comm, "worker");
    EXPECT_EQ(sample.count, 50u);
    EXPECT_EQ(sample.sample_type, SampleType::kOnCpu);
    ASSERT_EQ(sample.user_stack.size(), 3u);
    // 反转为 root → leaf
    EXPECT_EQ(sample.user_stack[0].address, 0x100u);
    EXPECT_EQ(sample.user_stack[1].address, 0x200u);
    EXPECT_EQ(sample.user_stack[2].address, 0x300u);
}

TEST_F(OnCpuProfileSourceTest, PauseStopsAndResumeRebaselines) {
    ASSERT_TRUE(source_->Init(MakeConfig()).ok());
    ASSERT_TRUE(source_->Start().ok());
    OnCpuStackCount record;
    record.pid = 1234;
    record.comm = "worker";
    record.user_addresses = {0x100};
    record.count = 10;
    backend_->snapshot = {record};
    ASSERT_TRUE(source_->Collect().ok());  // baseline

    ASSERT_TRUE(source_->Pause().ok());
    EXPECT_TRUE(backend_->paused_);
    ASSERT_TRUE(source_->Collect().ok());
    EXPECT_TRUE(source_->Collect().value()->Empty());

    ASSERT_TRUE(source_->Resume().ok());
    EXPECT_FALSE(backend_->paused_);
    record.count = 20;
    backend_->snapshot = {record};
    // Resume 后第一轮重新建立基线，不把暂停期间的数据计入。
    auto after_resume = source_->Collect();
    ASSERT_TRUE(after_resume.ok());
    EXPECT_TRUE(after_resume.value()->Empty());

    record.count = 25;
    backend_->snapshot = {record};
    auto delta = source_->Collect();
    ASSERT_TRUE(delta.ok());
    ASSERT_EQ(delta.value()->stack_samples().size(), 1u);
    EXPECT_EQ(delta.value()->stack_samples()[0].count, 5u);
}

TEST_F(OnCpuProfileSourceTest, PropagatesBackendSupportError) {
    backend_->support_error_ =
        Status::Error(StatusCode::kPermissionDenied, "no CAP_BPF");
    EXPECT_EQ(source_->CheckSupport().code(), StatusCode::kPermissionDenied);
}

TEST_F(OnCpuProfileSourceTest, DefaultBackendReportsBuildOrPermissionState) {
    OnCpuProfileSource source;  // 默认后端
    const StatusCode code = source.CheckSupport().code();
#if defined(ILLUMINATOR_HAVE_EBPF)
    // --config=ebpf 时会链接真实后端：测试机可能缺少 BTF/perf 权限，
    // 也可能恰好具备权限；这里只验证不会返回“功能未实现”的静默状态。
    EXPECT_TRUE(code == StatusCode::kOk || code == StatusCode::kUnavailable ||
                code == StatusCode::kPermissionDenied);
#else
    EXPECT_EQ(code, StatusCode::kUnavailable);
#endif
}

TEST_F(OnCpuProfileSourceTest, RejectsInvalidConfig) {
    OnCpuProfileSource source(backend_);
    ConfigValue no_targets;
    no_targets.Set("sample_hz", 49);
    EXPECT_EQ(source.Init(no_targets).code(), StatusCode::kInvalidArgument);

    ConfigValue bad_hz = MakeConfig();
    bad_hz.Set("sample_hz", int64_t{0});
    EXPECT_EQ(source.Init(bad_hz).code(), StatusCode::kInvalidArgument);

    ConfigValue bad_depth = MakeConfig();
    bad_depth.Set("stack_depth", 200);
    EXPECT_EQ(source.Init(bad_depth).code(), StatusCode::kInvalidArgument);

    ConfigValue bad_mode = MakeConfig();
    bad_mode.Set("mode", "stream");
    EXPECT_EQ(source.Init(bad_mode).code(), StatusCode::kUnimplemented);
}

TEST_F(OnCpuProfileSourceTest, ReconfigureRequiresRestart) {
    ASSERT_TRUE(source_->Init(MakeConfig()).ok());
    auto status = source_->Reconfigure(MakeConfig());
    EXPECT_EQ(status.code(), StatusCode::kRequiresRestart);
}

}  // namespace
}  // namespace illuminator
