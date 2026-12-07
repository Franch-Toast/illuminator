#include "src/core/backpressure.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <thread>

namespace illuminator::core {

TEST(BackpressureTest, EntersAtHighWatermarkAndRecoversAtLowWatermark) {
    Backpressure pressure(BackpressureLimits{100, 1000, 2000});

    EXPECT_TRUE(pressure.TryAcquire(80, 800, 1600).ok());
    EXPECT_EQ(pressure.state(), BackpressureState::kPressured);
    EXPECT_EQ(pressure.backpressure_events(), 1u);

    pressure.Release(29, 299, 599);
    EXPECT_EQ(pressure.state(), BackpressureState::kPressured);
    pressure.Release(1, 1, 1);
    EXPECT_EQ(pressure.state(), BackpressureState::kNormal);

    EXPECT_FALSE(pressure.TryAcquire(101, 0, 0).ok());
    EXPECT_EQ(pressure.dropped(), 1u);
    EXPECT_EQ(pressure.backpressure_events(), 2u);
}

TEST(BackpressureTest, CapacityLimitsRejectWithoutChangingUsage) {
    Backpressure pressure(BackpressureLimits{10, 100, 200});
    ASSERT_TRUE(pressure.TryAcquire(5, 50, 100).ok());

    EXPECT_FALSE(pressure.TryAcquire(6, 1, 1).ok());
    EXPECT_EQ(pressure.records(), 5u);
    EXPECT_EQ(pressure.bytes(), 50u);
    EXPECT_EQ(pressure.global_bytes(), 100u);
}

TEST(BackpressureTest,
     ProcessBudgetIsSharedAndRecoversWhenAnotherAccountReleases) {
    Backpressure a({1000, 1000, 100}), b({1000, 1000, 100});
    ASSERT_TRUE(a.TryAcquire(1, 60, 60).ok());
    EXPECT_EQ(b.TryAcquire(1, 60, 60).code(), StatusCode::kBackpressure);
    EXPECT_EQ(b.dropped(), 1u);
    EXPECT_EQ(b.global_bytes(), 60u);
    EXPECT_EQ(b.state(), BackpressureState::kPressured);
    a.Release(1, 60, 60);
    EXPECT_EQ(b.state(), BackpressureState::kNormal);
    ASSERT_TRUE(b.TryAcquire(1, 60, 60).ok());
}

TEST(BackpressureTest, ConcurrentAccountsCannotOversubscribeProcessBudget) {
    std::array<Backpressure, 8> accounts;
    std::array<std::thread, 8> threads;
    std::atomic<size_t> admitted{0};
    for (size_t i = 0; i < threads.size(); ++i)
        threads[i] = std::thread([&, i] {
            // Global capacity is 64 MiB, so exactly four 16 MiB reservations
            // fit.
            if (accounts[i].TryAcquire(0, 0, 16 * 1024 * 1024).ok())
                ++admitted;
        });
    for (auto& thread : threads)
        thread.join();
    EXPECT_EQ(admitted.load(), 4u);
    EXPECT_EQ(accounts[0].global_bytes(), 64u * 1024 * 1024);
}

}  // namespace illuminator::core
