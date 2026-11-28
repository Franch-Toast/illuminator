#include "src/data/aggregator.h"

#include <algorithm>

namespace illuminator::data {
namespace {

using core::Status;
using core::StatusCode;
constexpr uint64_t kNsPerSecond = 1000000000;

uint64_t key(uint32_t instance, uint32_t series) {
    return (uint64_t{instance} << 32) | series;
}

uint64_t saturated_add(uint64_t left, uint64_t right) {
    return left > UINT64_MAX - right ? UINT64_MAX : left + right;
}

}  // namespace

void NumericStats::add(double value) noexcept {
    if (!count) {
        min = max = value;
    } else {
        min = std::min(min, value);
        max = std::max(max, value);
    }
    ++count;
    last = value;
    sum += value;
}

Aggregator::Aggregator() : Aggregator(Options{}) {}

Aggregator::Aggregator(Options options) : options_(std::move(options)) {
    auto& windows = options_.rollup_seconds;
    std::sort(windows.begin(), windows.end());
    windows.erase(std::unique(windows.begin(), windows.end()), windows.end());
    windows.erase(std::remove(windows.begin(), windows.end(), 0),
                  windows.end());
}

Aggregator::Series::Series(size_t capacity, const std::vector<uint32_t>& sizes)
    : raw(capacity), rates(capacity) {
    for (const auto seconds : sizes)
        windows.emplace_back(seconds, capacity);
}

void Aggregator::Window::flush() {
    uint64_t cumulative = 0;
    for (auto& count : pending->histogram) {
        cumulative = saturated_add(cumulative, count);
        count = cumulative;
    }
    retained.push(std::move(*pending));
    pending.reset();
}

void Aggregator::Window::advance(uint64_t ts) {
    if (pending && ts / width_ns > pending->ts_ns / width_ns)
        flush();
}

CounterRate Aggregator::counter_rate(uint64_t previous_ts, uint64_t previous,
                                     uint64_t ts, uint64_t value) noexcept {
    if (ts <= previous_ts)
        return {};
    const bool reset = value < previous;
    const auto delta = reset ? value : value - previous;
    return {{static_cast<double>(delta) * kNsPerSecond / (ts - previous_ts)},
            reset};
}

uint64_t Aggregator::to_steady(uint64_t epoch_ns) const noexcept {
    if (epoch_ns >= options_.epoch_anchor_ns)
        return saturated_add(options_.steady_anchor_ns, epoch_ns - options_.epoch_anchor_ns);
    const auto delta = options_.epoch_anchor_ns - epoch_ns;
    return delta > options_.steady_anchor_ns ? 0 : options_.steady_anchor_ns - delta;
}

uint64_t Aggregator::epoch(uint64_t steady_ns) const noexcept {
    if (steady_ns >= options_.steady_anchor_ns) {
        return saturated_add(options_.epoch_anchor_ns,
                             steady_ns - options_.steady_anchor_ns);
    }
    const auto difference = options_.steady_anchor_ns - steady_ns;
    return difference > options_.epoch_anchor_ns
               ? 0
               : options_.epoch_anchor_ns - difference;
}

Status Aggregator::consume(const BatchPool::Batch& batch) {
    if (!batch)
        return Status::Error(StatusCode::kInvalidArgument, "missing batch");
    DecodedBatch decoded;
    const auto status = Codec::decode(batch.data(), batch.size(), &decoded);
    if (!status.ok())
        return status;
    return consume(decoded, batch.series());
}

Status Aggregator::consume(const DecodedBatch& batch,
                           const SeriesRegistry::Instance& dictionary) {
    // Validate the entire batch before updating retention.
    std::unordered_map<uint32_t, uint64_t> last_timestamps;
    for (const auto& chunk : batch.chunks) {
        const auto* entry = dictionary.find(chunk.series_id);
        if (!entry || chunk.value_type != entry->value_type ||
            chunk.timestamps.empty() || !chunk.value_words ||
            chunk.values.size() % chunk.value_words ||
            chunk.values.size() / chunk.value_words !=
                chunk.timestamps.size() ||
            (chunk.value_type == IL_TYPE_HISTOGRAM
                 ? chunk.value_words != entry->bucket_bounds.size()
                 : chunk.value_words != 1 ||
                       (chunk.value_type != IL_TYPE_GAUGE &&
                        chunk.value_type != IL_TYPE_COUNTER))) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "chunk conflicts with dictionary");
        }
        const auto* series = find(dictionary.id(), chunk.series_id);
        const auto [it, inserted] = last_timestamps.try_emplace(
            chunk.series_id, series && series->last_ts ? *series->last_ts : 0);
        if (chunk.timestamps.front() < it->second ||
            !std::is_sorted(chunk.timestamps.begin(), chunk.timestamps.end())) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "series timestamps out of order");
        }
        it->second = chunk.timestamps.back();
    }

    for (const auto& chunk : batch.chunks) {
        auto& series =
            series_
                .try_emplace(key(dictionary.id(), chunk.series_id),
                             options_.retention_points, options_.rollup_seconds)
                .first->second;
        for (size_t i = 0; i < chunk.timestamps.size(); ++i) {
            const auto ts = chunk.timestamps[i];
            const auto output_ts = epoch(ts);
            const auto values = chunk.values.begin() + i * chunk.value_words;
            series.raw.push({output_ts, {values, values + chunk.value_words}});
            std::optional<double> numeric;
            if (chunk.value_type == IL_TYPE_COUNTER) {
                if (series.last_ts) {
                    const auto rate = counter_rate(
                        *series.last_ts, series.last_counter, ts, *values);
                    series.resets += rate.reset;
                    numeric = rate.rate;
                    if (numeric)
                        series.rates.push({output_ts, *numeric});
                }
                if (!series.last_ts || ts != *series.last_ts)
                    series.last_counter = *values;
            } else if (chunk.value_type == IL_TYPE_GAUGE) {
                numeric = Codec::gauge_value(*values);
            }
            series.last_ts = ts;
            for (auto& window : series.windows) {
                const auto start =
                    output_ts / window.width_ns * window.width_ns;
                if (start / window.width_ns < watermark_ns_ / window.width_ns)
                    continue;
                window.advance(output_ts);
                if (!numeric && chunk.value_type != IL_TYPE_HISTOGRAM)
                    continue;
                if (!window.pending)
                    window.pending = RollupPoint{start, {}, {}};
                if (numeric) {
                    window.pending->numeric.add(*numeric);
                } else {
                    auto& counts = window.pending->histogram;
                    counts.resize(chunk.value_words);
                    for (size_t j = 0; j < counts.size(); ++j)
                        counts[j] = saturated_add(counts[j], values[j]);
                }
            }
        }
    }
    return Status::Ok();
}

void Aggregator::advance(uint64_t steady_now_ns) {
    watermark_ns_ = std::max(watermark_ns_, epoch(steady_now_ns));
    for (auto& [id, series] : series_) {
        for (auto& window : series.windows)
            window.advance(watermark_ns_);
    }
}

void Aggregator::erase_instance(uint32_t instance) {
    for (auto it = series_.begin(); it != series_.end();) {
        if (it->first >> 32 == instance) {
            it = series_.erase(it);
        } else {
            ++it;
        }
    }
}

const Aggregator::Series* Aggregator::find(uint32_t instance,
                                           uint32_t series) const {
    const auto it = series_.find(key(instance, series));
    return it == series_.end() ? nullptr : &it->second;
}

std::vector<RawPoint> Aggregator::raw(uint32_t instance, uint32_t series,
                                      uint64_t from, uint64_t to) const {
    const auto* state = find(instance, series);
    return state ? state->raw.range(from, to) : std::vector<RawPoint>();
}

std::vector<NumericPoint> Aggregator::rates(uint32_t instance, uint32_t series,
                                            uint64_t from, uint64_t to) const {
    const auto* state = find(instance, series);
    return state ? state->rates.range(from, to) : std::vector<NumericPoint>();
}

std::vector<RollupPoint> Aggregator::rollups(uint32_t instance, uint32_t series,
                                             uint32_t seconds, uint64_t from,
                                             uint64_t to) const {
    if (const auto* state = find(instance, series)) {
        for (const auto& window : state->windows) {
            if (window.seconds == seconds)
                return window.retained.range(from, to);
        }
    }
    return {};
}

uint64_t Aggregator::counter_resets(uint32_t instance, uint32_t series) const {
    const auto* state = find(instance, series);
    return state ? state->resets : 0;
}

}  // namespace illuminator::data
