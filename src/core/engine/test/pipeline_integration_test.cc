// 执行器与业务协议的回归验证：保护事件顺序、配置和资源边界。
#include <gtest/gtest.h>
#include <atomic>
#include <future>
#include <thread>
#include <unistd.h>
#include "src/core/engine/test/executor_test_support.h"
namespace illuminator {
namespace {
using namespace test;
TEST(PipelineIntegrationTest, DirectCallsSerialAndOrdered) {
    CapturedOutput output;
    PipelineExecutor p("ordered");
    auto first = std::make_shared<Node>();
    auto second = std::make_shared<Node>();
    std::thread::id previous;
    uint64_t previous_turn = 0;
    std::atomic<int> active{0};
    first->fn = [&](const TestEvent& e, PipelineOutput& o) {
        if (e.kind != PipelineEventKind::kData)
            return Status::Ok();
        EXPECT_EQ(active.fetch_add(1), 0);
        previous = std::this_thread::get_id();
        previous_turn = p.GetSnapshot().turns;
        active.fetch_sub(1);
        return o.Emit(e.MutableData());
    };
    second->fn = [&](const TestEvent& e, PipelineOutput& o) {
        if (e.kind != PipelineEventKind::kData)
            return Status::Ok();
        if (p.GetSnapshot().turns == previous_turn) {
            EXPECT_EQ(previous, std::this_thread::get_id());
        }
        return o.Emit(e.MutableData());
    };
    auto business = std::make_shared<detail::ExecutorCallbacks>();
    business->run = [first, second](const PipelineEvent& e, PipelineProgress&,
                                    PipelineOutput& out) {
        PipelineOutput intermediate;
        auto st = first->Execute(TestEvent(e), intermediate);
        if (!st.ok())
            return st;
        for (auto& b : intermediate.Take()) {
            st = second->Execute(TestEvent(PipelineEvent::Data(std::move(b))),
                                 out);
            if (!st.ok())
                return st;
        }
        return Status::Ok();
    };
    ASSERT_TRUE(p.BindCallbacks("business", business).ok());
    ASSERT_TRUE(p.AddSink("out", output.Sink()).ok());
    ASSERT_TRUE(p.Start().ok());
    for (int i = 0; i < 30; ++i)
        ASSERT_TRUE(p.Enqueue(Batch(i)).ok());
    ASSERT_TRUE(p.Stop().ok());
    ASSERT_EQ(output.sequence.size(), 30u);
    for (size_t i = 0; i < output.sequence.size(); ++i)
        EXPECT_EQ(output.sequence[i], i);
    EXPECT_TRUE(output.read_only);
    EXPECT_EQ(output.ends, 1u);
}
TEST(PipelineIntegrationTest, BusinessWindowFlushesDataBeforeOutputMarker) {
    CapturedOutput output;
    PipelineExecutor p("aggregate");
    auto aggregate = [] {
        auto total = std::make_shared<uint64_t>(0);
        return std::make_shared<Node>(
            [total](const TestEvent& e, PipelineOutput& o) {
                if (e.kind == PipelineEventKind::kData) {
                    *total += e.Data()->sequence();
                    return Status::Ok();
                }
                if ((e.kind == PipelineEventKind::kFlush ||
                     e.kind == PipelineEventKind::kEndInput) &&
                    *total) {
                    auto batch = Batch(*total);
                    *total = 0;
                    return o.Emit(batch);
                }
                return Status::Ok();
            });
    };
    ASSERT_TRUE(p.BindCallbacks("a", aggregate()).ok());
    ASSERT_TRUE(p.AddSink("out", output.Sink()).ok());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch(2)).ok());
    ASSERT_TRUE(p.Enqueue(Batch(3)).ok());
    ASSERT_TRUE(p.InjectFlush().ok());
    ASSERT_TRUE(p.Enqueue(Batch(7)).ok());
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{5, 7}));
    EXPECT_EQ(output.flushes, 2u);
    EXPECT_EQ(output.ends, 1u);
}
TEST(PipelineIntegrationTest, SlowCollectionCannotBeOvertakenByFlush) {
    Gate gate;
    CapturedOutput output;
    std::vector<std::string> order;
    PipelineExecutor p("collection");
    auto input =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kTimer) {
                gate.Enter();
                order.push_back("collect");
                return o.Emit(Batch());
            }
            if (e.kind == PipelineEventKind::kFlush)
                order.push_back("flush");
            return Status::Ok();
        });
    Assemble(p, input, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(
        p.Trigger("input", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    EXPECT_TRUE(gate.Wait());
    EXPECT_TRUE(p.InjectFlush().ok());
    gate.Open();
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(order, (std::vector<std::string>{"collect", "flush"}));
}
TEST(PipelineIntegrationTest, IndependentPipelinesExecuteInParallel) {
    Gate one, two;
    CapturedOutput out1, out2;
    auto pool = std::make_shared<ThreadPool>(2);
    PipelineExecutor a("a"), b("b");
    auto block = [](Gate& gate) {
        return std::make_shared<Node>(
            [&gate](const TestEvent& e, PipelineOutput& o) {
                if (e.kind == PipelineEventKind::kData) {
                    gate.Enter();
                    return o.Emit(e.MutableData());
                }
                return Status::Ok();
            });
    };
    Assemble(a, block(one), out1.Sink());
    Assemble(b, block(two), out2.Sink());
    a.SetProcessPool(pool);
    b.SetProcessPool(pool);
    ASSERT_TRUE(a.Start().ok());
    ASSERT_TRUE(b.Start().ok());
    EXPECT_TRUE(a.Enqueue(Batch()).ok());
    EXPECT_TRUE(b.Enqueue(Batch()).ok());
    EXPECT_TRUE(one.Wait());
    EXPECT_TRUE(two.Wait());
    one.Open();
    two.Open();
    EXPECT_TRUE(a.Stop().ok());
    EXPECT_TRUE(b.Stop().ok());
}
TEST(PipelineIntegrationTest,
     LongChainYieldsAndResumesWithoutReplayingActions) {
    CapturedOutput output;
    PipelineExecutor p("long");
    std::vector<int> counts(32);
    auto workflow = std::make_shared<Node>();
    workflow->continuation = [&](const PipelineEvent& e,
                                 PipelineProgress& progress,
                                 PipelineOutput& out) {
        if (e.kind != PipelineEventKind::kData)
            return Status::Ok();
        ++counts[progress.stage++];
        if (progress.stage < counts.size()) {
            progress.Yield();
            return Status::Ok();
        }
        return out.Emit(e.MutableData());
    };
    ASSERT_TRUE(p.BindCallbacks("business", workflow).ok());
    ASSERT_TRUE(p.AddSink("out", output.Sink()).ok());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch(42)).ok());
    ASSERT_TRUE(p.Stop().ok());
    for (int n : counts)
        EXPECT_EQ(n, 1);
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{42}));
    EXPECT_GT(p.GetSnapshot().turns, 4u);
}
// 续跑跨 turn 后，后续采集与 Flush 仍不能越过第一事件的最后一个阶段。
TEST(PipelineIntegrationTest, ContinuationCompletesBeforeFollowingEvents) {
    PipelineExecutor p("continuation-order");
    CapturedOutput captured;
    std::vector<int> order;
    auto workflow = std::make_shared<detail::ExecutorCallbacks>();
    workflow->run = [&](const PipelineEvent& e, PipelineProgress& progress,
                        PipelineOutput& out) {
        if (e.kind == PipelineEventKind::kData) {
            order.push_back(int(e.Data()->sequence() * 100 + progress.stage));
            if (++progress.stage < 12) {
                progress.Yield();
                return Status::Ok();
            }
            return out.Emit(e.MutableData());
        }
        if (e.kind == PipelineEventKind::kFlush)
            order.push_back(999);
        return Status::Ok();
    };
    Assemble(p, workflow, captured.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch(1)).ok());
    ASSERT_TRUE(p.Enqueue(Batch(2)).ok());
    ASSERT_TRUE(p.InjectFlush().ok());
    ASSERT_TRUE(p.Stop().ok());
    ASSERT_EQ(order.size(), 25u);
    for (int i = 0; i < 12; ++i) {
        EXPECT_EQ(order[i], 100 + i);
        EXPECT_EQ(order[i + 12], 200 + i);
    }
    EXPECT_EQ(order.back(), 999);
    EXPECT_EQ(captured.sequence, (std::vector<uint64_t>{1, 2}));
}
TEST(PipelineIntegrationTest, MultipleOutputsAreDepthFirst) {
    CapturedOutput output;
    PipelineExecutor p("fanout");
    auto node =
        std::make_shared<Node>([](const TestEvent& e, PipelineOutput& o) {
            if (e.kind != PipelineEventKind::kData)
                return Status::Ok();
            auto s = o.Emit(Batch(e.Data()->sequence() * 10));
            if (!s.ok())
                return s;
            return o.Emit(Batch(e.Data()->sequence() * 10 + 1));
        });
    Assemble(p, node, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch(1)).ok());
    ASSERT_TRUE(p.Enqueue(Batch(2)).ok());
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{10, 11, 20, 21}));
}
TEST(PipelineIntegrationTest, CapacityWaitWakesWithoutDroppingWork) {
    Gate gate;
    CapturedOutput output;
    ThreadPool::Options options;
    options.threads = 1;
    options.max_in_flight = 1;
    auto pool = std::make_shared<ThreadPool>(options);
    auto held = pool->Submit([&] { gate.Enter(); });
    EXPECT_TRUE(gate.Wait());
    PipelineExecutor p("waiting");
    Assemble(p, std::make_shared<Node>(), output.Sink());
    p.SetProcessPool(pool);
    EXPECT_TRUE(p.Start().ok());
    EXPECT_TRUE(p.Enqueue(Batch(9)).ok());
    EXPECT_EQ(p.GetSnapshot().scheduling, "waiting");
    gate.Open();
    held.get();
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{9}));
}
TEST(PipelineIntegrationTest, FaultStopsAdmissionAndPreservesError) {
    CapturedOutput output;
    PipelineExecutor p("fault");
    Assemble(p, std::make_shared<Node>([](const TestEvent& e, PipelineOutput&) {
                 if (e.kind == PipelineEventKind::kData)
                     throw std::runtime_error("bad node");
                 return Status::Ok();
             }),
             output.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(p.Enqueue(Batch()).ok());
    ASSERT_TRUE(p.WaitIdle());
    EXPECT_FALSE(p.Enqueue(Batch()).ok());
    EXPECT_EQ(p.GetSnapshot().lifecycle, "failed");
    EXPECT_NE(p.GetSnapshot().last_error.find("bad node"), std::string::npos);
    EXPECT_TRUE(p.Stop().ok());
}
TEST(PipelineIntegrationTest, RejectsDuplicateAndIncompatibleNodes) {
    PipelineExecutor p("invalid");
    auto node = std::make_shared<Node>();
    EXPECT_TRUE(p.BindCallbacks("x", node).ok());
    EXPECT_FALSE(p.BindCallbacks("y", node).ok());
    EXPECT_TRUE(p.AddSink("out", node).ok());
    EXPECT_TRUE(p.Start().ok());
    EXPECT_TRUE(p.Stop().ok());
}
TEST(PipelineIntegrationTest, ReadableOneShotDispatchesOnWorker) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    auto loop = CreatePlatformEventLoop();
    ASSERT_TRUE(loop->Start().ok());
    CapturedOutput output;
    PipelineExecutor p("fd");
    std::atomic<int> reads{0};
    auto node =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind != PipelineEventKind::kReadable)
                return Status::Ok();
            char byte;
            if (read(fds[0], &byte, 1) != 1)
                return Status::Error(StatusCode::kInternal, "read failed");
            ++reads;
            return o.Emit(Batch());
        });
    node->triggers = {{PipelineEventKind::kReadable, 0ms, fds[0], 7}};
    Assemble(p, node, output.Sink());
    p.SetEventLoop(loop.get());
    ASSERT_TRUE(p.Start().ok());
    EXPECT_EQ(write(fds[1], "x", 1), 1);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (reads.load() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(reads.load(), 1);
    ASSERT_TRUE(p.Stop().ok());
    loop->Stop();
    close(fds[0]);
    close(fds[1]);
}
TEST(PipelineIntegrationTest, FdNotificationSurvivesFullInputQueue) {
    int fds[2];
    ASSERT_EQ(pipe(fds), 0);
    auto loop = CreatePlatformEventLoop();
    ASSERT_TRUE(loop->Start().ok());
    Gate gate;
    CapturedOutput output;
    std::atomic<int> reads{0};
    PipelineExecutor p("full-fd", 1);
    auto node =
        std::make_shared<Node>([&](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kData) {
                gate.Enter();
                return o.Emit(e.MutableData());
            }
            if (e.kind == PipelineEventKind::kReadable) {
                char byte;
                if (read(fds[0], &byte, 1) == 1)
                    ++reads;
            }
            return Status::Ok();
        });
    node->triggers = {{PipelineEventKind::kReadable, 0ms, fds[0], 3}};
    Assemble(p, node, output.Sink());
    p.SetEventLoop(loop.get());
    ASSERT_TRUE(p.Start().ok());
    EXPECT_TRUE(p.Enqueue(Batch(1)).ok());
    EXPECT_TRUE(gate.Wait());
    EXPECT_TRUE(p.Enqueue(Batch(2)).ok());
    EXPECT_EQ(write(fds[1], "x", 1), 1);
    // Barrier ensures the event thread has dispatched the readable
    // notification.
    std::promise<void> barrier;
    auto ready = barrier.get_future();
    EXPECT_TRUE(loop->Post([&] { barrier.set_value(); }).ok());
    EXPECT_EQ(ready.wait_for(2s), std::future_status::ready);
    gate.Open();
    EXPECT_TRUE(p.WaitIdle());
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (reads == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_EQ(reads, 1);
    EXPECT_TRUE(p.Stop().ok());
    loop->Stop();
    close(fds[0]);
    close(fds[1]);
}
TEST(PipelineIntegrationTest, MetadataTracksProducerAndConfigurationRevision) {
    PipelineExecutor p("metadata");
    auto node =
        std::make_shared<Node>([](const TestEvent& e, PipelineOutput& o) {
            if (e.kind == PipelineEventKind::kTimer)
                return o.Emit(Batch());
            return Status::Ok();
        });
    std::vector<uint32_t> revisions;
    auto sink = std::make_shared<Node>(
        [&](const TestEvent& e, PipelineOutput&) {
            if (e.kind == PipelineEventKind::kData) {
                EXPECT_EQ(e.Data()->source_plugin_id(), "in");
                EXPECT_EQ(e.Data()->producer_plugin_id(), "in");
                revisions.push_back(e.Data()->source_config_revision());
            }
            return Status::Ok();
        },
        true);
    ASSERT_TRUE(p.BindCallbacks("in", node, 8).ok());
    ASSERT_TRUE(p.AddSink("out", sink).ok());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(
        p.Trigger("in", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    ASSERT_TRUE(p.Pause().ok());
    ASSERT_TRUE(p.Reconfigure("in", {}).ok());
    ASSERT_TRUE(p.Resume().ok());
    ASSERT_TRUE(
        p.Trigger("in", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(revisions, (std::vector<uint32_t>{8, 9}));
}
TEST(PipelineIntegrationTest, TimerOutputsHaveIncreasingSequences) {
    PipelineExecutor p("source-sequences");
    CapturedOutput output;
    auto node =
        std::make_shared<Node>([](const TestEvent& e, PipelineOutput& out) {
            if (e.kind == PipelineEventKind::kTimer) {
                auto status = out.Emit(Batch());
                if (!status.ok())
                    return status;
                return out.Emit(Batch());
            }
            return Status::Ok();
        });
    Assemble(p, node, output.Sink());
    ASSERT_TRUE(p.Start().ok());
    ASSERT_TRUE(
        p.Trigger("input", TestEvent::Signal(PipelineEventKind::kTimer)).ok());
    ASSERT_TRUE(p.Stop().ok());
    EXPECT_EQ(output.sequence, (std::vector<uint64_t>{1, 2}));
}
}  // namespace
}  // namespace illuminator
