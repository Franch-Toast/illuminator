#include "src/core/lifecycle.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <gtest/gtest.h>

namespace illuminator::core {

TEST(LifecycleGateTest, SerializesStepAndWaitsForInflightToDrain) {
    LifecycleGate gate;
    ASSERT_TRUE(gate.Start().ok());
    ASSERT_TRUE(gate.BeginStep().ok());
    EXPECT_FALSE(gate.BeginStep().ok());
    ASSERT_TRUE(gate.BeginStop().ok());
    EXPECT_FALSE(gate.BeginStep().ok());

    std::atomic<bool> finished{false};
    Status wait_status =
        Status::Error(StatusCode::kInternal, "wait not completed");
    std::thread waiter([&] {
        wait_status = gate.WaitForQuiescence(std::chrono::seconds(1));
        finished.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_FALSE(finished.load(std::memory_order_acquire));
    EXPECT_EQ(gate.in_flight(), 1u);
    gate.EndStep();
    waiter.join();

    EXPECT_TRUE(wait_status.ok());
    EXPECT_EQ(gate.in_flight(), 0u);
    EXPECT_EQ(gate.state(), LifecycleState::kStopped);
}

}  // namespace illuminator::core
