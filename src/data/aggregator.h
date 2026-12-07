#ifndef ILLUMINATOR_SRC_DATA_AGGREGATOR_H_
#define ILLUMINATOR_SRC_DATA_AGGREGATOR_H_

#include <optional>
#include <unordered_map>

#include "src/data/batch_builder.h"
#include "src/data/retention.h"

namespace illuminator::data {

struct CounterRate {
    std::optional<double> rate;
    bool reset = false;
};

struct NumericStats {
    uint64_t count = 0;
    double min = 0;
    double max = 0;
    double last = 0;
    long double sum = 0;

    void add(double value) noexcept;
    double avg() const noexcept {
        return count ? static_cast<double>(sum / count) : 0;
    }
};

struct NumericPoint {
    uint64_t ts_ns;
    double value;
};

struct RawPoint {
    uint64_t ts_ns;
    std::vector<uint64_t> words;
};

struct RollupPoint {
    uint64_t ts_ns;
    NumericStats numeric;
    // Exported rollups expose cumulative bucket counts.
    std::vector<uint64_t> histogram;
};

class Aggregator {
   public:
    struct Options {
        size_t retention_points = 600;
        std::vector<uint32_t> rollup_seconds{1, 10, 60};
        uint64_t steady_anchor_ns = 0;
        uint64_t epoch_anchor_ns = 0;
    };

    Aggregator();
    explicit Aggregator(Options options);

    // L1 is owned by a single worker; publish copies to readers on a different
    // lane.
    [[nodiscard]] core::Status consume(const BatchPool::Batch& batch);
    [[nodiscard]] core::Status consume(
        const DecodedBatch& batch, const SeriesRegistry::Instance& dictionary);
    void advance(uint64_t steady_now_ns);
    void erase_instance(uint32_t instance);

    std::vector<RawPoint> raw(uint32_t instance, uint32_t series,
                              uint64_t from = 0,
                              uint64_t to = UINT64_MAX) const;
    std::vector<NumericPoint> rates(uint32_t instance, uint32_t series,
                                    uint64_t from = 0,
                                    uint64_t to = UINT64_MAX) const;
    std::vector<RollupPoint> rollups(uint32_t instance, uint32_t series,
                                     uint32_t window_seconds, uint64_t from = 0,
                                     uint64_t to = UINT64_MAX) const;
    uint64_t counter_resets(uint32_t instance, uint32_t series) const;
    static CounterRate counter_rate(uint64_t previous_ts, uint64_t previous,
                                    uint64_t ts, uint64_t value) noexcept;
    uint64_t to_epoch(uint64_t steady_ns) const noexcept {
        return epoch(steady_ns);
    }
    uint64_t to_steady(uint64_t epoch_ns) const noexcept;

   private:
    struct Window {
        Window(uint32_t seconds, size_t capacity)
            : seconds(seconds),
              width_ns(uint64_t{seconds} * 1000000000),
              retained(capacity) {}
        void advance(uint64_t ts);
        void flush();

        uint32_t seconds;
        uint64_t width_ns;
        std::optional<RollupPoint> pending;
        Retention<RollupPoint> retained;
    };

    struct Series {
        Series(size_t capacity, const std::vector<uint32_t>& windows);
        Retention<RawPoint> raw;
        Retention<NumericPoint> rates;
        std::vector<Window> windows;
        std::optional<uint64_t> last_ts;
        uint64_t last_counter = 0;
        uint64_t resets = 0;
    };

    uint64_t epoch(uint64_t steady_ns) const noexcept;
    const Series* find(uint32_t instance, uint32_t series) const;
    Options options_;
    std::unordered_map<uint64_t, Series> series_;
    uint64_t watermark_ns_ = 0;
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_AGGREGATOR_H_
