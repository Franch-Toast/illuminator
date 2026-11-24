// Pipeline 继承契约回归：验证跨 turn 顺序、销毁屏障与真实 On-CPU 组件组合。
// 使用 Gate/fake backend，不依赖时间猜测、目标进程或内核 attach 权限。
#include <gtest/gtest.h>
#include <atomic>
#include <future>
#include "pipelines/on_cpu_profile_pipeline.h"
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator {
namespace {
using namespace test;
struct LifetimeProbe {
    Gate gate;
    std::atomic<bool> destroyed{false};
    bool end_alive = false, stop_alive = false;
    std::vector<int> order;
};
class OwnedPipeline final : public Pipeline {
   public:
    explicit OwnedPipeline(LifetimeProbe& probe) : probe_(probe) {}
    ~OwnedPipeline() override { probe_.destroyed = true; }
    PipelineDescription Describe() const override {
        return {"owned", "4", "生命周期测试", {}};
    }

   protected:
    Status OnEvent(const PipelineEvent& e, PipelineProgress& p,
                   PipelineOutput& out) override {
        if (e.kind == PipelineEventKind::kData) {
            if (p.stage == 0) {
                // 析构请求在这个成员仍被访问时到达，必须等待续跑全部完成。
                probe_.gate.Enter();
                probe_.order.push_back(*member_);
                p.stage = 1;
                p.Yield();
                return Status::Ok();
            }
            probe_.order.push_back(2);
            return out.Emit(e.batch);
        }
        if (e.kind == PipelineEventKind::kFlush)
            probe_.order.push_back(3);
        if (e.kind == PipelineEventKind::kEndInput)
            probe_.end_alive = *member_ == 1;
        return Status::Ok();
    }
    Status OnStopResources() override {
        probe_.stop_alive = *member_ == 1;
        return Status::Ok();
    }

   private:
    LifetimeProbe& probe_;
    std::unique_ptr<int> member_ = std::make_unique<int>(1);
};
TEST(PipelineBusinessTest, LastOwnerDrainsBeforeDerivedMembersAreDestroyed) {
    LifetimeProbe probe;
    CapturedOutput output;
    auto p = MakePipeline<OwnedPipeline>(probe);
    ASSERT_TRUE(p->Init("owned", {}).ok());
    ASSERT_TRUE(p->AddOutput("file", output.Sink()).ok());
    ASSERT_TRUE(p->Start().ok());
    ASSERT_TRUE(p->Enqueue(Batch()).ok());
    // 避免 ASSERT 提前退出时让析构永远等 Gate。
    const bool entered = probe.gate.Wait();
    EXPECT_TRUE(entered);
    EXPECT_TRUE(p->InjectFlush().ok());
    auto destroy =
        std::async(std::launch::async,
                   [owned = std::move(p)]() mutable { owned.reset(); });
    EXPECT_EQ(destroy.wait_for(30ms), std::future_status::timeout);
    EXPECT_FALSE(probe.destroyed);
    probe.gate.Open();
    destroy.get();
    EXPECT_TRUE(probe.destroyed);
    EXPECT_TRUE(probe.end_alive);
    EXPECT_TRUE(probe.stop_alive);
    EXPECT_EQ(probe.order, (std::vector<int>{1, 2, 3}));
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{1}));
}
// 快照计数按次递增，使最终 EndInput 窗口是否输出可以被精确验证。
class CountingBackend final : public OnCpuProfileBackend {
   public:
    Status CheckSupport() const override { return Status::Ok(); }
    Status Start(const OnCpuProfileConfig&) override {
        started = true;
        return Status::Ok();
    }
    Status Pause() override {
        paused = true;
        return Status::Ok();
    }
    Status Resume() override {
        paused = false;
        return Status::Ok();
    }
    Status Stop() override {
        started = false;
        return Status::Ok();
    }
    Status Snapshot(std::vector<OnCpuStackCount>* out) override {
        OnCpuStackCount c;
        c.pid = 1234;
        c.comm = "fake";
        c.user_stack_id = 1;
        c.user_addresses = {0x200, 0x100};
        c.count = ++reads * 10;
        *out = {c};
        return Status::Ok();
    }
    bool started = false, paused = false;
    size_t reads = 0;
};
class ProfileOutput final : public Output {
   public:
    const char* Name() const override { return "profile_output"; }
    const char* Version() const override { return "4"; }
    Status Write(ConstDataBatchPtr b) override {
        batches.push_back(std::move(b));
        return Status::Ok();
    }
    std::vector<ConstDataBatchPtr> batches;
};
TEST(PipelineBusinessTest, OnCpuSubclassProcessesDeltasAndFinalWindow) {
    auto backend = std::make_shared<CountingBackend>();
    auto p = MakePipeline<OnCpuProfilePipeline>(backend);
    ConfigValue config;
    config.Set("target_pids._size", 1);
    config.Set("target_pids.0", 1234);
    config.Set("symbolizer.resolve_user", false);
    config.Set("symbolizer.resolve_kernel", false);
    ASSERT_TRUE(p->Init("profile", config).ok());
    auto out = std::make_shared<ProfileOutput>();
    ASSERT_TRUE(p->AddOutput("file", out).ok());
    // 不设置 EventLoop，显式触发保证测试不受宿主时钟影响。
    ASSERT_TRUE(p->Start().ok());
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(
            p->Trigger(PipelineEvent::Signal(PipelineEventKind::kTimer)).ok());
        ASSERT_TRUE(p->WaitIdle());
    }
    ASSERT_TRUE(p->Stop().ok());
    EXPECT_FALSE(backend->started);
    EXPECT_TRUE(backend->paused);
    ASSERT_EQ(out->batches.size(), 2u);  // 第二周期差分 + 停止时最后窗口。
    for (const auto& b : out->batches) {
        ASSERT_EQ(b->stack_samples().size(), 1u);
        const auto& sample = b->stack_samples()[0];
        EXPECT_EQ(sample.count, 10u);
        ASSERT_EQ(sample.user_stack.size(), 2u);
        EXPECT_EQ(sample.user_stack[0].address, 0x100u);
    }
    EXPECT_EQ(p->GetSnapshot().completion, "complete");
}
}  // namespace
}  // namespace illuminator
