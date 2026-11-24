// Pipeline 子类与管理契约的确定性回归。
#include <gtest/gtest.h>
#include <future>
#include "pipelines/infra/pipeline_manager.h"
#include "src/pipelines/test/callback_pipeline.h"
namespace illuminator {
namespace {
using namespace test;
RuntimeConfig Config() {
    RuntimeConfig c;
    PipelineSpec input;
    input.id = "src";
    input.type = "pm_input";
    OutputSpec sink;
    sink.id = "out";
    sink.type = "pm_output";
    input.outputs = {sink};
    c.pipelines = {input};
    return c;
}
OperationResult Await(PipelineManager& m, uint64_t id) {
    auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto op = m.GetOperation(id);
        if (op.ok() && op->state != "pending" && op->state != "running")
            return *op;
        std::this_thread::yield();
    }
    OperationResult timeout;
    timeout.state = "timeout";
    timeout.status =
        Status::Error(StatusCode::kUnavailable, "operation timeout");
    return timeout;
}
class PipelineManagerTest : public ::testing::Test {
   protected:
    void SetUp() override {
        auto& m = PipelineManager::Instance();
        ASSERT_TRUE(m.Stop().ok());
        ASSERT_TRUE(m.ApplyConfig(RuntimeConfig{}).ok());
        PipelineRegistry::Instance().Register(
            "pm_input", [] { return MakePipeline<CallbackPipeline>(); });
        OutputRegistry::Instance().Register("pm_output", [] {
            return std::make_shared<Node>(Node::Fn{}, true);
        });
    }
    void TearDown() override {
        EXPECT_TRUE(PipelineManager::Instance().Stop().ok());
    }
};
TEST_F(PipelineManagerTest, LifecycleAndPipelineWidePause) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    auto pause = m.Pause("src");
    ASSERT_TRUE(pause.ok());
    EXPECT_TRUE(Await(m, *pause).status.ok());
    EXPECT_EQ(m.GetSnapshot("src")->applied_state, "paused");
    EXPECT_EQ(m.GetSnapshot("out").status().code(), StatusCode::kNotFound);
    auto resume = m.Resume("src");
    ASSERT_TRUE(resume.ok());
    EXPECT_TRUE(Await(m, *resume).status.ok());
    EXPECT_EQ(m.GetSnapshot("src")->applied_state, "running");
    EXPECT_TRUE(m.Stop().ok());
    EXPECT_EQ(m.GetSnapshot("src")->applied_state, "stopped");
}
TEST_F(PipelineManagerTest,
       ReconfigureChecksRevisionAndPublishesOnlyOnSuccess) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    EXPECT_EQ(m.Reconfigure("src", {}, 99).status().code(),
              StatusCode::kConflict);
    auto op = m.Reconfigure("src", {}, 1);
    ASSERT_TRUE(op.ok());
    ASSERT_TRUE(Await(m, *op).status.ok());
    EXPECT_EQ(m.GetSnapshot("src")->applied_revision, 2u);
}
TEST_F(PipelineManagerTest, SnapshotDoesNotWaitForResourceOperation) {
    Gate gate;
    auto input = std::make_shared<Node>();
    input->reconfigure = [&](const ConfigValue&) {
        gate.Enter();
        return Status::Ok();
    };
    PipelineRegistry::Instance().Register(
        "pm_input", [input] { return MakePipeline<CallbackPipeline>(input); });
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    auto op = m.Reconfigure("src", {}, 1);
    ASSERT_TRUE(op.ok());
    EXPECT_TRUE(gate.Wait());
    auto query =
        std::async(std::launch::async, [&] { return m.GetSnapshot("src"); });
    EXPECT_EQ(query.wait_for(100ms), std::future_status::ready);
    gate.Open();
    EXPECT_TRUE(query.get().ok());
    EXPECT_TRUE(Await(m, *op).status.ok());
    // 移除注册表对测试栈上捕获对象的引用，避免后续用例保留悬空闭包。
    PipelineRegistry::Instance().Register(
        "pm_input", [] { return MakePipeline<CallbackPipeline>(); });
}
TEST_F(PipelineManagerTest,
       FailedConfigurationKeepsAppliedRevisionAndReportsError) {
    auto input = std::make_shared<Node>();
    input->reconfigure = [](const ConfigValue&) {
        return Status::Error(StatusCode::kInvalidArgument, "invalid update");
    };
    PipelineRegistry::Instance().Register(
        "pm_input", [input] { return MakePipeline<CallbackPipeline>(input); });
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    auto op = m.Reconfigure("src", {}, 1);
    ASSERT_TRUE(op.ok());
    EXPECT_FALSE(Await(m, *op).status.ok());
    auto snapshot = m.GetSnapshot("src");
    EXPECT_EQ(snapshot->applied_revision, 1u);
    EXPECT_FALSE(snapshot->last_error.empty());
}
// 移除完整 Pipeline 必须先安全排空，内部输出不作为管理实例暴露。
TEST_F(PipelineManagerTest, RemovesWholePipelineAtRuntime) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    EXPECT_EQ(m.RemovePipeline("out").status().code(), StatusCode::kNotFound);
    auto op = m.RemovePipeline("src");
    ASSERT_TRUE(op.ok());
    EXPECT_TRUE(Await(m, *op).status.ok());
    EXPECT_FALSE(m.GetSnapshot("src").ok());
}
TEST_F(PipelineManagerTest, InvalidConfigurationPreservesLastValidPipelines) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    auto c = Config();
    c.api_version = 3;
    EXPECT_FALSE(m.ApplyConfig(c).ok());
    c = Config();
    c.pipelines[0].type = "missing";
    EXPECT_EQ(m.ApplyConfig(c).code(), StatusCode::kNotFound);
    c = Config();
    c.pipelines[0].outputs[0].type = "missing";
    EXPECT_EQ(m.ApplyConfig(c).code(), StatusCode::kNotFound);
    EXPECT_TRUE(m.GetSnapshot("src").ok());
}
TEST_F(PipelineManagerTest, ConfigurationCannotBeReplacedWhileRunning) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    EXPECT_EQ(m.ApplyConfig(Config()).code(), StatusCode::kConflict);
}
TEST_F(PipelineManagerTest, QueuedStaleUpdateDoesNotChangeDesiredRevision) {
    Gate gate;
    auto input = std::make_shared<Node>();
    input->reconfigure = [&](const ConfigValue&) {
        gate.Enter();
        return Status::Ok();
    };
    PipelineRegistry::Instance().Register(
        "pm_input", [input] { return MakePipeline<CallbackPipeline>(input); });
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    auto first = m.Reconfigure("src", {}, 1);
    ASSERT_TRUE(first.ok());
    EXPECT_TRUE(gate.Wait());
    auto stale = m.Reconfigure("src", {}, 1);
    gate.Open();
    ASSERT_TRUE(stale.ok());
    EXPECT_TRUE(Await(m, *first).status.ok());
    EXPECT_EQ(Await(m, *stale).status.code(), StatusCode::kConflict);
    auto snap = m.GetSnapshot("src");
    EXPECT_EQ(snap->applied_revision, 2u);
    EXPECT_EQ(snap->desired_revision, 2u);
}
TEST_F(PipelineManagerTest, UpdateRevisionSurvivesResumeFailure) {
    auto input = std::make_shared<Node>();
    input->resume = [] {
        return Status::Error(StatusCode::kUnavailable, "resume failed");
    };
    PipelineRegistry::Instance().Register(
        "pm_input", [input] { return MakePipeline<CallbackPipeline>(input); });
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    auto update = m.Reconfigure("src", {}, 1);
    ASSERT_TRUE(update.ok());
    auto result = Await(m, *update);
    EXPECT_FALSE(result.status.ok());
    EXPECT_EQ(result.revision, 2u);
    auto snap = m.GetSnapshot("src");
    EXPECT_EQ(snap->applied_revision, 2u);
    EXPECT_EQ(snap->applied_state, "paused");
}
TEST_F(PipelineManagerTest, RejectsObjectSharingAcrossPipelines) {
    auto input = MakePipeline<CallbackPipeline>();
    PipelineRegistry::Instance().Register("pm_input",
                                          [input] { return input; });
    auto c = Config();
    auto in = c.pipelines[0];
    in.id = "src2";
    c.pipelines.push_back(in);
    EXPECT_EQ(PipelineManager::Instance().ApplyConfig(c).code(),
              StatusCode::kInvalidArgument);
}
// 同一宿主中可独立启停某业务；重新启动必须分配新会话。
TEST_F(PipelineManagerTest, PerPipelineRestartCreatesNewSession) {
    auto& m = PipelineManager::Instance();
    ASSERT_TRUE(m.ApplyConfig(Config()).ok());
    ASSERT_TRUE(m.Start().ok());
    const auto first = m.GetSnapshot("src")->runtime.session_id;
    auto stop = m.StopPipeline("src");
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(Await(m, *stop).status.ok());
    EXPECT_EQ(m.GetSnapshot("src")->runtime.completion, "complete");
    auto start = m.StartPipeline("src");
    ASSERT_TRUE(start.ok());
    ASSERT_TRUE(Await(m, *start).status.ok());
    EXPECT_GT(m.GetSnapshot("src")->runtime.session_id, first);
}
}  // namespace
}  // namespace illuminator
