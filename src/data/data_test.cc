#include <gtest/gtest.h>

#include "src/data/aggregator.h"
#include "src/data/downsampler.h"
#include "src/data/status_map.h"

namespace illuminator::data {
namespace {

struct BuilderFixture : testing::Test {
    static BatchBuilder* builder_from(void* ctx) noexcept {
        return static_cast<BatchBuilder*>(ctx);
    }

    SeriesRegistry registry{{2, 3}};
    std::shared_ptr<SeriesRegistry::Instance> series = registry.make_instance(
        1, {{"counter", "count", IL_TYPE_COUNTER, {}},
            {"gauge", "", IL_TYPE_GAUGE, {}},
            {"hist", "ms", IL_TYPE_HISTOGRAM, {1, 10, 100}}});
    BatchPool pool{3, 128};
    std::vector<BatchPool::Batch> output;
    BatchBuilder builder{pool, series, [this](BatchPool::Batch batch) {
                             output.push_back(std::move(batch));
                         }};
    il_host_v1 abi{};
    int instance = 0;

    void SetUp() override {
        abi.ctx = &builder;
        BatchBuilder::install<builder_from>(abi);
    }

    uint32_t register_series(const char* name, uint8_t type) {
        uint32_t id = 0;
        EXPECT_TRUE(
            series->series(to_abi(name), nullptr, nullptr, 0, type, &id).ok());
        return id;
    }
};

TEST(Codec, WireOffsetsAndRoundTripAcrossEncodings) {
    const uint64_t counter_times[] = {1401, 3401, 4401};
    const uint64_t counters[] = {1, 258, UINT64_MAX};
    const uint64_t gauge_times[] = {1400, 3444};
    const uint64_t gauges[] = {Codec::gauge_bits(-4.5), Codec::gauge_bits(1.5)};
    const uint64_t hist_times[] = {2400};
    const uint64_t counts[] = {2, 1, 3};
    const ChunkInput inputs[] = {
        {1, IL_TYPE_COUNTER, 3, 1, counter_times, counters},
        {2, IL_TYPE_GAUGE, 2, 1, gauge_times, gauges,
         TimestampEncoding::kAbsoluteNs},
        {3, IL_TYPE_HISTOGRAM, 1, 3, hist_times, counts},
    };
    uint8_t bytes[200]{};
    size_t size = 0;
    ASSERT_TRUE(Codec::encode(inputs, 3, kBatchDropped | kBatchFinal, bytes,
                              sizeof(bytes), &size)
                    .ok());
    EXPECT_EQ(size, 32 + 56 + 48 + 48);
    EXPECT_EQ(bytes[0], 'I');
    EXPECT_EQ(bytes[3], '1');
    EXPECT_EQ(bytes[4], 1);
    EXPECT_EQ(bytes[6], 1);
    EXPECT_EQ(bytes[8], 3);
    EXPECT_EQ(bytes[12], size - 32);
    EXPECT_EQ(bytes[24], 3);
    EXPECT_EQ(bytes[32], 1);
    EXPECT_EQ(bytes[36], 3);
    EXPECT_EQ(bytes[40], 56);
    EXPECT_EQ(bytes[44], 0);
    EXPECT_EQ(bytes[45], IL_TYPE_COUNTER);
    EXPECT_EQ(bytes[60], 0);
    EXPECT_EQ(bytes[64], 1);

    DecodedBatch result;
    ASSERT_TRUE(Codec::decode(bytes, size, &result).ok());
    EXPECT_EQ(result.base_ts_ns, 1400);
    ASSERT_EQ(result.chunks.size(), 3);
    EXPECT_EQ(result.chunks[0].timestamps,
              (std::vector<uint64_t>{1400, 3400, 4400}));
    EXPECT_EQ(result.chunks[0].values,
              (std::vector<uint64_t>{1, 258, UINT64_MAX}));
    EXPECT_EQ(result.chunks[1].timestamps.back(), 3444);
    EXPECT_EQ(Codec::gauge_value(result.chunks[1].values.front()), -4.5);
    EXPECT_EQ(result.chunks[2].values, (std::vector<uint64_t>{2, 1, 3}));
}

TEST(Codec, RejectsMalformedLengthPaddingAndTimestamps) {
    uint64_t times[] = {1000, 2000, 3000};
    const uint64_t values[] = {2, 4, 8};
    const ChunkInput chunk{1, IL_TYPE_COUNTER, 3, 1, times, values};
    uint8_t bytes[96]{};
    size_t size = 0;
    ASSERT_TRUE(Codec::encode(&chunk, 1, 0, bytes, sizeof(bytes), &size).ok());
    DecodedBatch result;
    EXPECT_FALSE(Codec::decode(bytes, size - 1, &result).ok());
    bytes[60] = 1;
    EXPECT_FALSE(Codec::decode(bytes, size, &result).ok());
    bytes[60] = 0;
    times[2] = 999;
    EXPECT_FALSE(Codec::encode(&chunk, 1, 0, bytes, sizeof(bytes), &size).ok());
    times[2] = 1000 + (uint64_t{UINT32_MAX} + 1) * 1000;
    EXPECT_FALSE(Codec::encode(&chunk, 1, 0, bytes, sizeof(bytes), &size).ok());
}

TEST_F(BuilderFixture, DictionaryBoundsSortedLabelsAndMonotonicIds) {
    const il_str keys[] = {to_abi("b"), to_abi("a")};
    const il_str vals[] = {to_abi("2"), to_abi("1")};
    uint32_t id = 0;
    ASSERT_TRUE(
        series->series(to_abi("gauge"), keys, vals, 2, IL_TYPE_GAUGE, &id)
            .ok());
    const il_str reversed_keys[] = {keys[1], keys[0]};
    const il_str reversed_vals[] = {vals[1], vals[0]};
    uint32_t duplicate = 0;
    EXPECT_TRUE(series
                    ->series(to_abi("gauge"), reversed_keys, reversed_vals, 2,
                             IL_TYPE_GAUGE, &duplicate)
                    .ok());
    EXPECT_EQ(id, duplicate);
    EXPECT_EQ(series->find(id)->labels.front().first, "a");
    const auto counter = register_series("counter", IL_TYPE_COUNTER);
    EXPECT_EQ(series->find(counter)->unit, "count");
    EXPECT_EQ(series
                  ->series(to_abi("other"), nullptr, nullptr, 0, IL_TYPE_GAUGE,
                           &duplicate)
                  .code(),
              core::StatusCode::kQuota);
    EXPECT_EQ(series->series_overflow(), 1);
    EXPECT_EQ(series
                  ->series(to_abi("gauge"), keys, vals, 2, IL_TYPE_COUNTER,
                           &duplicate)
                  .code(),
              core::StatusCode::kConfiguration);
    EXPECT_EQ(
        series
            ->series(to_abi("gauge"), keys, vals, 17, IL_TYPE_GAUGE, &duplicate)
            .code(),
        core::StatusCode::kInvalidArgument);
    auto other = registry.make_instance(2);
    ASSERT_TRUE(other
                    ->series(to_abi("other"), nullptr, nullptr, 0,
                             IL_TYPE_GAUGE, &duplicate)
                    .ok());
    auto third = registry.make_instance(3);
    EXPECT_EQ(third
                  ->series(to_abi("other"), nullptr, nullptr, 0, IL_TYPE_GAUGE,
                           &duplicate)
                  .code(),
              core::StatusCode::kQuota);
    EXPECT_TRUE(third->global_limit_reached());
    auto prior = other->snapshot();
    const auto retired_id = prior->front()->id;
    other.reset();
    ASSERT_TRUE(third
                    ->series(to_abi("other"), nullptr, nullptr, 0,
                             IL_TYPE_GAUGE, &duplicate)
                    .ok());
    EXPECT_GT(duplicate, retired_id);
    EXPECT_EQ(prior->front()->instance, 2);
}

TEST_F(BuilderFixture, StepBudgetCommitOwnershipAndStaleHandles) {
    void* batch = nullptr;
    EXPECT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code,
              IL_ERR_STATE);
    const auto id = register_series("counter", IL_TYPE_COUNTER);
    {
        BatchBuilder::Call call(builder, &instance, {300, 64});
        ASSERT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code, IL_OK);
        ASSERT_EQ(abi.batch_append_counter(abi.ctx, batch, id, 1000, 17).code,
                  IL_OK);
        EXPECT_EQ(abi.batch_append_counter(abi.ctx, batch, id, 2000, 18).code,
                  IL_ERR_BACKPRESSURE);
        ASSERT_EQ(abi.batch_commit(abi.ctx, batch).code, IL_OK);
        EXPECT_EQ(abi.batch_commit(abi.ctx, batch).code, IL_ERR_STATE);
        EXPECT_EQ(call.bytes_written(), 64);
        EXPECT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code,
                  IL_ERR_BACKPRESSURE);
    }
    ASSERT_EQ(output.size(), 1);
    EXPECT_EQ(pool.checked_out(), 1);
    DecodedBatch decoded;
    ASSERT_TRUE(
        Codec::decode(output[0].data(), output[0].size(), &decoded).ok());
    EXPECT_EQ(decoded.flags, kBatchDropped);
    EXPECT_EQ(decoded.chunks.front().values.front(), 17);
    EXPECT_EQ(builder.dropped(), 2);
    output.clear();
    EXPECT_EQ(pool.checked_out(), 0);
}

TEST_F(BuilderFixture, AbandonedBatchAndFinalBatchAreFenced) {
    const auto id = register_series("hist", IL_TYPE_HISTOGRAM);
    const uint64_t counts[] = {1, 2, 3};
    {
        BatchBuilder::Call call(builder, &instance, {300, 256}, true);
        void* batch = nullptr;
        ASSERT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code, IL_OK);
        ASSERT_EQ(abi.batch_commit(abi.ctx, batch).code, IL_OK);
        ASSERT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code, IL_OK);
        EXPECT_EQ(
            abi.batch_append_hist(abi.ctx, batch, id, 1000, counts, 1).code,
            IL_ERR_INVALID_ARG);
        ASSERT_EQ(
            abi.batch_append_hist(abi.ctx, batch, id, 1000, counts, 3).code,
            IL_OK);
        ASSERT_EQ(abi.batch_commit(abi.ctx, batch).code, IL_OK);
        ASSERT_EQ(abi.batch_begin(abi.ctx, &instance, 128, &batch).code, IL_OK);
        ASSERT_EQ(
            abi.batch_append_hist(abi.ctx, batch, id, 1000, counts, 3).code,
            IL_OK);
    }
    ASSERT_EQ(output.size(), 2);
    EXPECT_EQ(output[0].data()[24], 0);
    EXPECT_EQ(output[1].data()[24], kBatchFinal | kBatchDropped);
    EXPECT_EQ(pool.checked_out(), 2);
    EXPECT_EQ(builder.dropped(), 1);
}

TEST_F(BuilderFixture, CounterDecreaseIsResetIncludingWraparound) {
    const auto id = register_series("counter", IL_TYPE_COUNTER);
    DecodedBatch batch;
    batch.chunks.push_back({id,
                            IL_TYPE_COUNTER,
                            1,
                            TimestampEncoding::kAbsoluteNs,
                            {0, 1000000000, 2000000000, 3000000000},
                            {UINT32_MAX - 1, 2, 7, 1}});
    Aggregator aggregator;
    ASSERT_TRUE(aggregator.consume(batch, *series).ok());
    EXPECT_EQ(aggregator.raw(1, id).size(), 4);
    const auto rates = aggregator.rates(1, id);
    ASSERT_EQ(rates.size(), 3);
    EXPECT_DOUBLE_EQ(rates[0].value, 2);
    EXPECT_DOUBLE_EQ(rates[1].value, 5);
    EXPECT_DOUBLE_EQ(rates[2].value, 1);
    EXPECT_EQ(aggregator.counter_resets(1, id), 2);
    EXPECT_EQ(Aggregator::counter_rate(20, 99, 20, 9).rate, std::nullopt);
}

TEST_F(BuilderFixture, EpochWindowGaugeStatisticsAndCumulativeHistogram) {
    const auto gauge = register_series("gauge", IL_TYPE_GAUGE);
    const auto hist = register_series("hist", IL_TYPE_HISTOGRAM);
    DecodedBatch batch;
    batch.chunks.push_back(
        {gauge,
         IL_TYPE_GAUGE,
         1,
         TimestampEncoding::kAbsoluteNs,
         {0, 500000000, 1000000000},
         {Codec::gauge_bits(-5), Codec::gauge_bits(7), Codec::gauge_bits(2)}});
    batch.chunks.push_back({hist,
                            IL_TYPE_HISTOGRAM,
                            3,
                            TimestampEncoding::kAbsoluteNs,
                            {0, 500000000},
                            {1, 2, 3, 2, 3, 4}});
    Aggregator aggregator({2, {1, 10, 60}, 0, 10000000000});
    ASSERT_TRUE(aggregator.consume(batch, *series).ok());
    EXPECT_EQ(aggregator.raw(1, gauge).size(), 2);
    const auto rollups = aggregator.rollups(1, gauge, 1);
    ASSERT_EQ(rollups.size(), 1);
    EXPECT_EQ(rollups[0].ts_ns, 10000000000);
    EXPECT_EQ(rollups[0].numeric.min, -5);
    EXPECT_EQ(rollups[0].numeric.max, 7);
    EXPECT_EQ(rollups[0].numeric.last, 7);
    EXPECT_EQ(rollups[0].numeric.avg(), 1);
    EXPECT_EQ(rollups[0].numeric.sum, 2);
    aggregator.advance(2000000000);
    ASSERT_EQ(aggregator.rollups(1, hist, 1).size(), 1);
    EXPECT_EQ(aggregator.rollups(1, hist, 1).front().histogram,
              (std::vector<uint64_t>{3, 8, 15}));
    EXPECT_EQ(aggregator.rollups(1, gauge, 1).size(), 2);
    EXPECT_TRUE(aggregator.rollups(1, gauge, 10).empty());
    aggregator.advance(10000000000);
    EXPECT_EQ(aggregator.rollups(1, gauge, 10).size(), 1);
}

TEST(DataQuery, RetentionAndDownsamplingKeepSpikes) {
    Retention<NumericPoint> ring(5);
    ring.push({0, 0});
    ring.push({1, 1});
    ring.push({2, 100});
    ring.push({3, -50});
    ring.push({4, 4});
    ring.push({5, 5});
    const auto range = ring.range();
    ASSERT_EQ(range.size(), 5);
    EXPECT_EQ(range.front().ts_ns, 1);
    const auto buckets = Downsampler::sample(range, 1, 5, 1, 2);
    ASSERT_EQ(buckets.size(), 2);
    EXPECT_EQ(buckets[0].numeric.max, 100);
    EXPECT_EQ(buckets[0].numeric.avg(), 50.5);
    EXPECT_EQ(buckets[1].numeric.min, -50);
    EXPECT_EQ(buckets[1].numeric.last, 5);
    EXPECT_EQ(buckets[1].numeric.count, 3);
}

}  // namespace
}  // namespace illuminator::data
