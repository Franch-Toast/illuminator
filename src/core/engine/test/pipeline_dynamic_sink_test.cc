// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#include <gtest/gtest.h>
#include <atomic>
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator {
namespace {
using namespace test;
TEST(PipelineOutputTest, SlowSinkDoesNotBlockNextCollectionAndPreservesOrder) {
    Gate gate;
    CapturedOutput captured;
    std::atomic<int> collections{0};
    PipelineExecutor p("async");
    auto step =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kTimer)
                return o.Emit(Batch(++collections));
            return Status::Ok();
        });
    auto sink = std::make_shared<Node>(
        [&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kData && e.Data()->sequence() == 1)
                gate.Enter();
            auto recorder = captured.Sink();
            return recorder->Execute(e, o);
        },
        true);
    Assemble(p, step, sink);
    ASSERT_TRUE(p.Start().ok());
    EXPECT_TRUE(
        p.Trigger("input", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    EXPECT_TRUE(gate.Wait());
    EXPECT_TRUE(
        p.Trigger("input", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (collections.load() < 2 &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(collections.load(), 2);
    gate.Open();
    EXPECT_TRUE(p.Stop().ok());
    EXPECT_EQ(captured.sequence, (std::vector<uint64_t>{1, 2}));
    EXPECT_TRUE(captured.read_only);
}
TEST(PipelineOutputTest, RemovingOutputDrainsAndClosesOnlyThatConnection) {
    CapturedOutput a, b;
    PipelineExecutor p("remove");
    auto node = std::make_shared<Node>();
    ASSERT_TRUE(p.BindCallbacks("in", node).ok());
    ASSERT_TRUE(p.AddSink("a", a.Sink()).ok());
    ASSERT_TRUE(p.AddSink("b", b.Sink()).ok());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch(1)).ok());
    ASSERT_TRUE(p.RemoveSinkRuntime("a").ok());
    ASSERT_TRUE(p.Enqueue(Batch(2)).ok());
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(a.sequence, (std::vector<uint64_t>{1}));
    EXPECT_EQ(a.ends, 1u);
    EXPECT_EQ(b.sequence, (std::vector<uint64_t>{1, 2}));
}
TEST(PipelineOutputTest, OutputBacklogIsBoundedAndDroppedIsReported) {
    Gate gate;
    PipelineExecutor p("bounded", 1);
    CapturedOutput output;
    auto sink = std::make_shared<Node>(
        [&](const TestEvent& e, PipelineOutput&) {
            if (e.kind == PipelineEventKind::kData) {
                gate.Enter();
            }
            return Status::Ok();
        },
        true);
    Assemble(p, std::make_shared<Node>(), sink);
    ASSERT_TRUE(p.Start().ok());
    EXPECT_TRUE(p.Enqueue(Batch()).ok());
    EXPECT_TRUE(gate.Wait());
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(p.Enqueue(Batch(i)).ok());
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (p.GetSnapshot().batches < static_cast<uint64_t>(i + 2) &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    }
    EXPECT_GT(p.GetSnapshot().output_dropped, 0u);
    gate.Open();
    EXPECT_TRUE(p.Stop().ok());
}
}  // namespace
}  // namespace illuminator
