#include "src/control/commands.h"
#include <gtest/gtest.h>
#include <thread>
namespace illuminator::control {
TEST(Control, BoundedQueueTargetSerializationAndPinnedResults) {
    Commands c(1);
    auto a = c.submit({CommandKind::kCreateInstance, "a"}, "a", "a");
    EXPECT_EQ(a.state, SubmissionState::kAccepted);
    EXPECT_EQ(c.submit({CommandKind::kCreateInstance, "b"}, "b", "b").state,
              SubmissionState::kFull);
    EXPECT_EQ(c.submit({CommandKind::kCreateInstance, "a"}, "c", "c").state,
              SubmissionState::kBusy);
    auto work = c.take();
    ASSERT_TRUE(work);
    c.finish(*work);
    for (int i = 0; i < 199; ++i) {
        auto name = std::to_string(i);
        ASSERT_EQ(
            c.submit({CommandKind::kCreateInstance, name}, name, name).state,
            SubmissionState::kAccepted);
        auto w = c.take();
        ASSERT_TRUE(w);
        c.finish(*w);
    }
    EXPECT_EQ(
        c.submit({CommandKind::kCreateInstance, "overflow"}, "z", "z").state,
        SubmissionState::kFull);
    auto replay = c.replay("a", "a");
    ASSERT_TRUE(replay);
    EXPECT_EQ(replay->operation->id, a.operation->id);
}
TEST(Control, DeadlineIsObservableBeforeNativeReturnAndCannotBecomeSuccess) {
    Commands commands;
    Command command{CommandKind::kCreateInstance, "slow"};
    command.deadline_ns = steady_ns() + 20000000;
    const auto reply = commands.submit(command, "timeout-key", "same-request");
    ASSERT_EQ(reply.state, SubmissionState::kAccepted);
    auto work = commands.take();
    ASSERT_TRUE(work);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto expired = commands.get(work->id);
    EXPECT_EQ(expired->state, OperationState::kFailed);
    EXPECT_EQ(expired->error->code, "timeout");
    EXPECT_EQ(expired->execution_pending, true);
    EXPECT_EQ(
        commands.submit({CommandKind::kDeleteInstance, "slow"}, "", "").state,
        SubmissionState::kBusy);
    const auto replay = commands.replay("timeout-key", "same-request");
    ASSERT_TRUE(replay);
    EXPECT_EQ(replay->operation->state, OperationState::kFailed);
    commands.finish(*work);
    EXPECT_EQ(commands.get(work->id)->state, OperationState::kFailed);
    EXPECT_EQ(commands.get(work->id)->execution_pending, false);
    EXPECT_FALSE(commands.active({Resource::kInstance, "slow"}));
    EXPECT_EQ(
        commands.submit({CommandKind::kDeleteInstance, "slow"}, "", "").state,
        SubmissionState::kAccepted);
}
TEST(Control, QueuedDeadlineExpiresWithoutEnteringManagement) {
    Commands commands;
    Command command{CommandKind::kDeleteInstance, "queued"};
    command.deadline_ns = steady_ns() + 10000000;
    const auto reply = commands.submit(command, "", "");
    ASSERT_EQ(reply.state, SubmissionState::kAccepted);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto expired = commands.operations("failed");
    ASSERT_EQ(expired.size(), 1u);
    EXPECT_EQ(expired[0].error->code, "timeout");
    EXPECT_FALSE(commands.take());
    EXPECT_FALSE(commands.active({Resource::kInstance, "queued"}));
}
TEST(Control, RelatedResourcesShareReservationsWithoutCollidingByName) {
    Commands commands;
    Command enable(CommandKind::kEnableFeature, "cpu");
    enable.instance_id = "feature-cpu";
    EXPECT_EQ(commands.submit(enable).state, SubmissionState::kAccepted);
    EXPECT_EQ(commands.submit({CommandKind::kCreateInstance, "cpu"}).state,
              SubmissionState::kAccepted);
    EXPECT_EQ(
        commands.submit({CommandKind::kCreateInstance, "feature-cpu"}).state,
        SubmissionState::kBusy);
    const auto work = commands.take();
    ASSERT_TRUE(work);
    commands.finish(*work);
    Command update(CommandKind::kUpdateInstance, "feature-cpu");
    update.owner_feature = "cpu";
    EXPECT_EQ(commands.submit(update).state, SubmissionState::kAccepted);
    EXPECT_EQ(commands.submit({CommandKind::kDisableFeature, "cpu"}).state,
              SubmissionState::kBusy);
}
}  // namespace illuminator::control
