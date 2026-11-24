// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#include <gtest/gtest.h>
#include <future>
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator {
namespace {
using namespace test;
TEST(StressTest, ConcurrentProducersPreserveAcceptedWorkAcrossPipelines) {
    auto process = std::make_shared<ThreadPool>(2),
         sink = std::make_shared<ThreadPool>(2);
    CapturedOutput out1, out2;
    PipelineExecutor a("a"), b("b");
    Assemble(a, std::make_shared<Node>(), out1.Sink());
    Assemble(b, std::make_shared<Node>(), out2.Sink());
    for (auto* p : {&a, &b}) {
        p->SetProcessPool(process);
        p->SetSinkPool(sink);
        ASSERT_TRUE(p->Start().ok());
    }
    std::atomic<uint64_t> accepted_a{0}, accepted_b{0};
    std::vector<std::future<void>> producers;
    for (int i = 0; i < 4; ++i)
        producers.push_back(std::async(std::launch::async, [&, i] {
            for (int j = 0; j < 300; ++j)
                if ((i % 2 ? a : b).Enqueue(Batch(i * 300 + j)).ok())
                    ++(i % 2 ? accepted_a : accepted_b);
        }));
    for (auto& f : producers)
        f.get();
    EXPECT_TRUE(a.Stop().ok());
    EXPECT_TRUE(b.Stop().ok());
    EXPECT_EQ(accepted_a + a.GetSnapshot().dropped, 600u);
    EXPECT_EQ(accepted_b + b.GetSnapshot().dropped, 600u);
    EXPECT_EQ(out1.sequence.size() + a.GetSnapshot().output_dropped,
              accepted_a.load());
    EXPECT_EQ(out2.sequence.size() + b.GetSnapshot().output_dropped,
              accepted_b.load());
    EXPECT_EQ(a.GetSnapshot().errors + b.GetSnapshot().errors, 0u);
}
}  // namespace
}  // namespace illuminator
