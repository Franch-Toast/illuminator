#include "src/testkit/fake_host.h"

#include <gtest/gtest.h>

namespace illuminator::testkit {

TEST(FakeHostTest, ExposesAbiCallbacksAndTracksCommittedBatch) {
    FakeHost fake;
    const il_host_v1* host = fake.api();
    EXPECT_EQ(host->abi_minor, IL_ABI_MINOR);
    EXPECT_EQ(host->struct_size, sizeof(il_host_v1));
    EXPECT_NE(host->now_ns(host->ctx), 0u);

    void* batch = nullptr;
    ASSERT_EQ(host->batch_begin(host->ctx, nullptr, 128, &batch).code, IL_OK);
    uint32_t series_id = 0;
    ASSERT_EQ(host->batch_series(host->ctx, batch, il_str{"cpu.usage", 9},
                                 nullptr, nullptr, 0, IL_TYPE_GAUGE, &series_id)
                  .code,
              IL_OK);
    ASSERT_EQ(
        host->batch_append_gauge(host->ctx, batch, series_id, 123, 42.0).code,
        IL_OK);
    ASSERT_EQ(host->batch_commit(host->ctx, batch).code, IL_OK);
    EXPECT_EQ(fake.committed_batches(), 1u);

    host->notify(host->ctx, nullptr, IL_SEV_WARN, il_str{"warning", 7},
                 il_str{"test", 4});
    host->log(host->ctx, IL_LOG_INFO, il_str{"logged", 6});
    EXPECT_EQ(fake.notification_count(), 1u);
    EXPECT_EQ(fake.log_count(), 1u);
}

}  // namespace illuminator::testkit
