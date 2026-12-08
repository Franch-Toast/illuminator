#include "src/runtime/metric_store.h"
#include "src/data/codec.h"
#include "src/data/downsampler.h"
#include <algorithm>

namespace illuminator::runtime {
using control::Json;

MetricStore::MetricStore(data::Aggregator::Options options, Publication& output)
    : publication(output),
      steady_anchor(options.steady_anchor_ns),
      epoch_anchor(options.epoch_anchor_ns),
      aggregator(std::move(options)) {}

void MetricStore::stop() {
    {
        std::lock_guard<std::mutex> lock(l1_mutex);
        l1_stopping = true;
    }
    l1_ready.notify_all();
}

std::map<uint32_t, size_t> MetricStore::series_counts() const {
    std::map<uint32_t, size_t> counts;
    const auto snapshot = std::atomic_load(&metric_snapshot);
    for (const auto& [id, metric] : *snapshot)
        ++counts[metric->entry->instance];
    return counts;
}

void MetricStore::batch(data::BatchPool::Batch b) {
    std::lock_guard<std::mutex> l(l1_mutex);
    if (batches.size() >= 512) {
        ++dropped_batches;
        return;
    }
    if (std::atomic_load(&retired_streams)->count(b.series().id())) {
        ++dropped_retired_batches;
        return;
    }
    batches.push_back({std::move(b), 0});
    l1_ready.notify_one();
}
void MetricStore::erase(uint32_t stream) {
    // 删除先发布 tombstone；L1 清理仅登记，不阻塞 management。
    auto retired = std::make_shared<std::set<uint32_t>>(
        *std::atomic_load(&retired_streams));
    retired->insert(stream);
    std::atomic_store(&retired_streams,
                      std::shared_ptr<const std::set<uint32_t>>(retired));
    publication.erase(stream);
    {
        std::lock_guard<std::mutex> lock(l1_mutex);
        for (auto it = batches.begin(); it != batches.end();) {
            if (it->batch && it->batch->series().id() == stream) {
                it = batches.erase(it);
                ++dropped_retired_batches;
            } else
                ++it;
        }
        ++pending_cleanups;
        batches.push_front({{}, stream});
    }
    l1_ready.notify_one();
}
// Note:.agents/notes/implemented/architecture/2026-11-26-adr-014-host-side-aggregation.md
void MetricStore::run() {
    while (true) {
        Item item;
        {
            std::unique_lock<std::mutex> l(l1_mutex);
            l1_ready.wait(l,
                          [this] { return l1_stopping || !batches.empty(); });
            if (batches.empty() && l1_stopping)
                break;
            item = std::move(batches.front());
            batches.pop_front();
        }
        data::SeriesRegistry::Dictionary affected;
        auto metrics =
            std::make_shared<MetricMap>(*std::atomic_load(&metric_snapshot));
        if (item.erase) {
            for (auto it = metrics->begin(); it != metrics->end();)
                if (it->second->entry->instance == item.erase)
                    it = metrics->erase(it);
                else
                    ++it;
            aggregator.erase_instance(item.erase);
        }
        if (item.batch) {
            auto& b = *item.batch;
            if (std::atomic_load(&retired_streams)->count(b.series().id())) {
                ++dropped_retired_batches;
                continue;
            }
            affected = *b.series().snapshot();
            auto s = aggregator.consume(b);
            if (!s.ok()) {
                ++dropped_batches;
                continue;
            }
            // Note:.agents/notes/implemented/architecture/2026-11-26-adr-014-host-side-aggregation.md
            data::Codec::translate_timestamps(b.mutable_data(), b.size(),
                                              steady_anchor, epoch_anchor);
            ++consumed_batches;
            publication.publish(
                std::make_shared<const data::BatchPool::Batch>(std::move(b)));
        }
        // L1 只发布有界 typed raw 快照；JSON 按查询构建，避免每批
        // 重建所有历史点的大量 map/string 分配拖延清理。
        const auto retired = std::atomic_load(&retired_streams);
        for (const auto& entry : affected) {
            if (retired->count(entry->instance))
                continue;
            auto record = std::make_shared<MetricRecord>();
            record->entry = entry;
            record->points = aggregator.raw(entry->instance, entry->id);
            (*metrics)[entry->id] = std::move(record);
        }
        std::atomic_store(&metric_snapshot,
                          std::shared_ptr<const MetricMap>(std::move(metrics)));
        if (item.erase)
            --pending_cleanups;
    }
}
Json MetricStore::query(const control::MetricQuery& q,
                        const std::map<uint32_t, std::string>& names) const {
    const auto from = q.from, to = q.to, step = q.step;
    const auto max = std::max(size_t{1}, q.max_points);
    Json out = Json::array();
    const auto retained = std::atomic_load(&metric_snapshot);
    const auto retired = std::atomic_load(&retired_streams);
    for (const auto& [series_id, record] : *retained) {
        const auto& entry = *record->entry;
        const auto id = entry.instance;
        if (retired->count(id) || !names.count(id))
            continue;
        if (q.instance && *q.instance != names.at(id) &&
            *q.instance != std::to_string(id))
            continue;
        if (q.metric && *q.metric != entry.metric)
            continue;
        Json labels = Json::object();
        for (const auto& [key, value] : entry.labels)
            labels[key] = value;
        Json s = {
            {"series_id", series_id},
            {"stream_id", id},
            {"instance", names.at(id)},
            {"metric", entry.metric},
            {"labels", labels},
            {"unit", entry.unit},
            {"type", entry.value_type == IL_TYPE_GAUGE     ? "gauge"
                     : entry.value_type == IL_TYPE_COUNTER ? "counter"
                                                           : "histogram"}};
        Json points = Json::array();
        for (const auto& point : record->points) {
            if (point.ts_ns < from || point.ts_ns > to || point.words.empty())
                continue;
            const auto value = entry.value_type == IL_TYPE_GAUGE
                                   ? data::Codec::gauge_value(point.words[0])
                                   : double(point.words[0]);
            points.push_back({{"t", point.ts_ns},
                              {"min", value},
                              {"max", value},
                              {"avg", value},
                              {"last", value},
                              {"count", 1}});
        }
        if (!points.empty() && (points.size() > max || step)) {
            std::vector<data::NumericPoint> input;
            for (const auto& p : points)
                input.push_back({p["t"], p["last"]});
            auto first = input.front().ts_ns, last = input.back().ts_ns;
            auto sampled = data::Downsampler::sample(
                input, first, last,
                std::max(step, std::max(uint64_t(1), (last - first) / max + 1)),
                max);
            points = Json::array();
            for (const auto& p : sampled)
                points.push_back({{"t", p.ts_ns},
                                  {"min", p.numeric.min},
                                  {"max", p.numeric.max},
                                  {"avg", p.numeric.avg()},
                                  {"last", p.numeric.last},
                                  {"count", p.numeric.count}});
        }
        s["points"] = points;
        if (q.catalog_only) {
            s["first_ts"] =
                points.empty() ? Json(nullptr) : points.front()["t"];
            s["last_ts"] = points.empty() ? Json(nullptr) : points.back()["t"];
            s["points"] = points.size();
        }
        out.push_back(std::move(s));
    }
    return {{"series", out}};
}
}  // namespace illuminator::runtime
