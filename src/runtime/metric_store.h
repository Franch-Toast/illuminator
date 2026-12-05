#pragma once

#include "src/control/view.h"
#include "src/data/aggregator.h"
#include "src/runtime/publication.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>

namespace illuminator::runtime {

// L1 独占聚合状态，查询方读取有界原始点快照，退役标记即时生效。
class MetricStore {
   public:
    MetricStore(data::Aggregator::Options options, Publication& publication);
    void batch(data::BatchPool::Batch batch);
    void erase(uint32_t stream);
    void run();
    void stop();
    control::Json query(const control::MetricQuery&,
                        const std::map<uint32_t, std::string>& names) const;
    std::map<uint32_t, size_t> series_counts() const;

    std::atomic<uint64_t> dropped_batches{0}, consumed_batches{0},
        dropped_retired_batches{0}, pending_cleanups{0};

   private:
    bool l1_stopping = false;
    std::mutex l1_mutex;
    std::condition_variable l1_ready;
    struct Item {
        std::optional<data::BatchPool::Batch> batch;
        uint32_t erase = 0;
    };
    std::deque<Item> batches;
    std::shared_ptr<const std::set<uint32_t>> retired_streams =
        std::make_shared<const std::set<uint32_t>>();
    Publication& publication;
    const uint64_t steady_anchor, epoch_anchor;
    data::Aggregator aggregator;
    struct MetricRecord {
        std::shared_ptr<const data::SeriesEntry> entry;
        std::vector<data::RawPoint> points;
    };
    using MetricMap = std::map<uint32_t, std::shared_ptr<const MetricRecord>>;
    std::shared_ptr<const MetricMap> metric_snapshot =
        std::make_shared<const MetricMap>();
};

}  // namespace illuminator::runtime
