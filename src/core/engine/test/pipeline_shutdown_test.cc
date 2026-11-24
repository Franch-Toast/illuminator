// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#include <gtest/gtest.h>
#include <future>
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator {
namespace {
using namespace test;
TEST(PipelineShutdownTest, TimeoutRetainsResourcesUntilExecuteReturns) {
    Gate gate;
    std::atomic<bool> stopped{false};
    CapturedOutput output;
    PipelineExecutor p("timeout");
    auto node =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kData) {
                gate.Enter();
                return o.Emit(e.MutableData());
            }
            return Status::Ok();
        });
    node->stop = [&] {
        stopped = true;
        return Status::Ok();
    };
    Assemble(p, node, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch()).ok());
    EXPECT_TRUE(gate.Wait());
    EXPECT_FALSE(p.Stop(1ms).ok());
    EXPECT_FALSE(stopped.load());
    gate.Open();
    EXPECT_TRUE(p.Stop().ok());
    EXPECT_TRUE(stopped.load());
    EXPECT_EQ(output.sequence.size(), 1u);
}
TEST(PipelineShutdownTest, DataQueueFullDoesNotPreventStop) {
    Gate gate;
    CapturedOutput output;
    PipelineExecutor p("full", 1);
    auto node =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kData) {
                gate.Enter();
                return o.Emit(e.MutableData());
            }
            return Status::Ok();
        });
    Assemble(p, node, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    EXPECT_TRUE(p.Enqueue(Batch(1)).ok());
    EXPECT_TRUE(gate.Wait());
    EXPECT_TRUE(p.Enqueue(Batch(2)).ok());
    EXPECT_TRUE(p.GetSnapshot().input_pressure);
    EXPECT_FALSE(p.Enqueue(Batch(3)).ok());
    auto stop = std::async(std::launch::async, [&] { return p.Stop(); });
    gate.Open();
    EXPECT_TRUE(stop.get().ok());
    EXPECT_FALSE(p.GetSnapshot().input_pressure);
    EXPECT_EQ(p.GetSnapshot().dropped, 1u);
    EXPECT_EQ(output.sequence.size() + p.GetSnapshot().output_dropped, 2u);
}
TEST(PipelineShutdownTest, IncompletePauseCannotReportSuccessfulResume) {
    PipelineExecutor p("pause-failure");
    CapturedOutput output;
    auto input = std::make_shared<Node>();
    input->pause = [] {
        return Status::Error(StatusCode::kUnavailable, "pause failed");
    };
    Assemble(p, input, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    EXPECT_FALSE(p.Pause().ok());
    EXPECT_EQ(p.GetSnapshot().lifecycle, "pausing");
    EXPECT_EQ(p.Resume().code(), StatusCode::kConflict);
    input->pause = {};
    EXPECT_TRUE(p.Pause().ok());
    EXPECT_TRUE(p.Resume().ok());
    EXPECT_TRUE(p.Stop().ok());
}
TEST(PipelineShutdownTest, StartFailureRollsBackInReverseOrder) {
    std::vector<int> trace;
    PipelineExecutor p("rollback");
    auto input = std::make_shared<Node>();
    auto output = std::make_shared<Node>(Node::Fn{}, true);
    input->start = [&] {
        trace.push_back(2);
        return Status::Error(StatusCode::kInternal, "start failed");
    };
    input->stop = [&] {
        trace.push_back(3);
        return Status::Ok();
    };
    output->start = [&] {
        trace.push_back(1);
        return Status::Ok();
    };
    output->stop = [&] {
        trace.push_back(4);
        return Status::Ok();
    };
    Assemble(p, input, output);
    EXPECT_FALSE(p.Start().ok());
    EXPECT_EQ(trace, (std::vector<int>{1, 2, 3, 4}));
}
// Start 部分成功后清理也失败，仍必须阻止替换并保留资源以供 Stop 重试。
TEST(PipelineShutdownTest, FailedStartRetainsResourceWhenRollbackFails) {
    PipelineExecutor p("partial-start");
    CapturedOutput captured;
    auto input = std::make_shared<Node>();
    int closes = 0;
    input->start = [] {
        return Status::Error(StatusCode::kUnavailable, "partial open");
    };
    input->stop = [&] {
        return ++closes == 1
                   ? Status::Error(StatusCode::kUnavailable, "close busy")
                   : Status::Ok();
    };
    Assemble(p, input, captured.Sink());
    EXPECT_FALSE(p.Start().ok());
    EXPECT_EQ(p.GetSnapshot().lifecycle, "stopping");
    EXPECT_FALSE(p.Start().ok());
    EXPECT_TRUE(p.Stop().ok());
    EXPECT_EQ(closes, 2);
    EXPECT_EQ(p.GetSnapshot().completion, "incomplete");
}
TEST(PipelineShutdownTest, CleanupFailureIsRetryable) {
    CapturedOutput output;
    PipelineExecutor p("cleanup");
    int attempts = 0;
    auto input = std::make_shared<Node>();
    input->stop = [&] {
        return ++attempts == 1
                   ? Status::Error(StatusCode::kUnavailable, "cleanup failed")
                   : Status::Ok();
    };
    Assemble(p, input, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    EXPECT_FALSE(p.Stop().ok());
    EXPECT_EQ(p.GetSnapshot().lifecycle, "stopping");
    EXPECT_TRUE(p.Stop().ok());
    EXPECT_EQ(attempts, 2);
}
}  // namespace
}  // namespace illuminator
