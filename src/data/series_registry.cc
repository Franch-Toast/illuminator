#include "src/data/series_registry.h"

#include <algorithm>
#include <array>

#include "src/data/status_map.h"

namespace illuminator::data {
namespace {

using core::Status;
using core::StatusCode;

auto by_id(const SeriesRegistry::Dictionary& entries, uint32_t id) {
    return std::lower_bound(
        entries.begin(), entries.end(), id,
        [](const auto& entry, uint32_t key) { return entry->id < key; });
}

}  // namespace

struct SeriesRegistry::State {
    explicit State(Limits limits) : limits(limits) {
        free_ids.reserve(limits.max_series_total);
    }

    Limits limits;
    std::mutex mutex;
    std::vector<uint32_t> free_ids;
    uint64_t next_id = 1;
    std::atomic<uint32_t> live{0};
};

SeriesRegistry::SeriesRegistry() : SeriesRegistry(Limits{}) {}
SeriesRegistry::SeriesRegistry(Limits limits)
    : state_(std::make_shared<State>(limits)) {}

SeriesRegistry::Instance::Instance(std::shared_ptr<State> state, uint32_t id,
                                   std::vector<MetricSchema> schema)
    : state_(std::move(state)), id_(id), schema_(std::move(schema)) {}

SeriesRegistry::Instance::~Instance() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& entry : *entries_)
        state_->free_ids.push_back(entry->id);
    state_->live.fetch_sub(entries_->size());
}

std::shared_ptr<SeriesRegistry::Instance> SeriesRegistry::make_instance(
    uint32_t id, std::vector<MetricSchema> schema) {
    std::lock_guard<std::mutex> lock(instances_mutex_);
    auto previous = std::atomic_load(&instances_);
    auto next = std::make_shared<Instances>();
    for (const auto& weak : *previous) {
        if (auto instance = weak.lock()) {
            if (instance->id() == id)
                return {};
            next->push_back(instance);
        }
    }
    auto instance =
        std::shared_ptr<Instance>(new Instance(state_, id, std::move(schema)));
    next->push_back(instance);
    std::atomic_store(&instances_,
                      std::shared_ptr<const Instances>(std::move(next)));
    return instance;
}

std::shared_ptr<const SeriesRegistry::Dictionary>
SeriesRegistry::Instance::snapshot() const noexcept {
    return std::atomic_load_explicit(&entries_, std::memory_order_acquire);
}

SeriesRegistry::Dictionary SeriesRegistry::snapshot() const {
    Dictionary result;
    const auto instances = std::atomic_load(&instances_);
    for (const auto& weak : *instances) {
        if (const auto instance = weak.lock()) {
            const auto entries = instance->snapshot();
            result.insert(result.end(), entries->begin(), entries->end());
        }
    }
    return result;
}

bool SeriesRegistry::Instance::global_limit_reached() const noexcept {
    return global_limit_reached_.load() &&
           state_->live.load() >= state_->limits.max_series_total;
}

const SeriesEntry* SeriesRegistry::Instance::find(uint32_t id) const noexcept {
    const auto entries = snapshot();
    const auto it = by_id(*entries, id);
    // Entries are insert-only and the instance owns their lifetime.
    return it == entries->end() || (*it)->id != id ? nullptr : it->get();
}

core::Status SeriesRegistry::Instance::series(il_str metric, const il_str* keys,
                                              const il_str* vals,
                                              uint32_t count, uint8_t type,
                                              uint32_t* id) {
    if (!metric.data || metric.len == 0 || !id || count > 16 ||
        (count && (!keys || !vals)) || type == 0 || type >= IL_TYPE__MAX) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "invalid series declaration");
    }
    std::array<std::pair<std::string_view, std::string_view>, 16> labels{};
    for (uint32_t i = 0; i < count; ++i) {
        if (!keys[i].data || keys[i].len == 0 || keys[i].len > 64 ||
            vals[i].len > 256 || (vals[i].len && !vals[i].data)) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "invalid series label");
        }
        labels[i] = {from_abi(keys[i]), from_abi(vals[i])};
    }
    std::sort(labels.begin(), labels.begin() + count);
    for (uint32_t i = 1; i < count; ++i) {
        if (labels[i - 1].first == labels[i].first) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "duplicate series label key");
        }
    }

    const auto name = from_abi(metric);
    const auto schema =
        std::find_if(schema_.begin(), schema_.end(),
                     [name](const auto& item) { return name == item.metric; });
    if ((schema != schema_.end() && schema->value_type &&
         schema->value_type != type) ||
        (type == IL_TYPE_HISTOGRAM &&
         (schema == schema_.end() || schema->bucket_bounds.empty()))) {
        return Status::Error(StatusCode::kConfiguration,
                             "series type conflicts with metric schema");
    }

    const auto current = snapshot();
    for (const auto& entry : *current) {
        if (entry->metric != name)
            continue;
        if (entry->value_type != type) {
            return Status::Error(StatusCode::kConfiguration,
                                 "metric already declared with another type");
        }
        const bool same_labels =
            entry->labels.size() == count &&
            std::equal(entry->labels.begin(), entry->labels.end(),
                       labels.begin(), [](const auto& left, const auto& right) {
                           return left.first == right.first &&
                                  left.second == right.second;
                       });
        if (same_labels) {
            *id = entry->id;
            return Status::Ok();
        }
    }

    std::lock_guard<std::mutex> lock(state_->mutex);
    const bool global_full =
        state_->live.load() >= state_->limits.max_series_total;
    global_limit_reached_.store(global_full);
    if (current->size() >= state_->limits.max_series_per_instance ||
        global_full) {
        overflow_.fetch_add(1);
        return Status::Error(StatusCode::kQuota, global_full
                                                     ? "global series limit"
                                                     : "instance series limit");
    }
    const uint32_t new_id =
        state_->free_ids.empty() ? state_->next_id : state_->free_ids.back();
    auto entry = std::make_shared<SeriesEntry>();
    entry->id = new_id;
    entry->instance = id_;
    entry->value_type = type;
    entry->metric = name;
    if (schema != schema_.end()) {
        entry->unit = schema->unit;
        entry->bucket_bounds = schema->bucket_bounds;
    }
    for (uint32_t i = 0; i < count; ++i)
        entry->labels.emplace_back(labels[i].first, labels[i].second);

    auto next = std::make_shared<Dictionary>(*current);
    next->insert(by_id(*next, new_id), std::move(entry));
    if (state_->free_ids.empty()) {
        ++state_->next_id;
    } else {
        state_->free_ids.pop_back();
    }
    state_->live.fetch_add(1);
    std::atomic_store_explicit(
        &entries_, std::shared_ptr<const Dictionary>(std::move(next)),
        std::memory_order_release);
    *id = new_id;
    return Status::Ok();
}

}  // namespace illuminator::data
