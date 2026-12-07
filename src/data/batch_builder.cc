#include "src/data/batch_builder.h"

#include <algorithm>
#include <mutex>
#include <utility>

#include "src/data/status_map.h"

namespace illuminator::data {
namespace {

std::atomic<uintptr_t> next_batch_token{1};

il_status error(il_errc code, const char* message) noexcept {
    return {code, to_abi(message)};
}

}  // namespace

struct BatchPool::Slab {
    explicit Slab(uint32_t capacity) : wire(capacity) {
        timestamps.reserve(capacity / 12);
        values.reserve(capacity / 8);
        chunks.reserve(capacity / 32);
    }

    std::vector<uint8_t> wire;
    std::vector<uint64_t> timestamps;
    std::vector<uint64_t> values;
    std::vector<ChunkInput> chunks;
    void* token = nullptr;
    size_t projected = kBatchHeaderBytes;
    size_t size = 0;
    size_t limit = 0;
    uint64_t charged_records = 0;
};

struct BatchPool::Account {
    explicit Account(core::BackpressureLimits limits)
        : pressure({limits.max_records, limits.max_bytes,
                    limits.max_global_bytes}) {}
    core::Backpressure pressure;
};

struct BatchPool::State {
    State(size_t count, uint32_t capacity, core::BackpressureLimits limits)
        : capacity(capacity), limits(limits) {
        for (size_t i = 0; i < count; ++i) {
            slabs.push_back(std::make_unique<Slab>(capacity));
            free.push_back(slabs.back().get());
        }
    }

    uint32_t capacity;
    core::BackpressureLimits limits;
    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Slab>> slabs;
    std::vector<Slab*> free;
    uint64_t queued_bytes = 0;
};

BatchPool::BatchPool(size_t count, uint32_t bytes,
                     core::BackpressureLimits limits)
    : state_(std::make_shared<State>(count, bytes, limits)) {}

size_t BatchPool::checked_out() const noexcept {
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->slabs.size() - state_->free.size();
}

BatchPool::Batch::Batch(
    std::shared_ptr<State> state, Slab* slab, std::shared_ptr<Account> account,
    std::shared_ptr<SeriesRegistry::Instance> series) noexcept
    : state_(std::move(state)),
      slab_(slab),
      account_(std::move(account)),
      series_(std::move(series)) {}

BatchPool::Batch::~Batch() {
    release();
}

BatchPool::Batch::Batch(Batch&& other) noexcept
    : state_(std::move(other.state_)),
      slab_(std::exchange(other.slab_, nullptr)),
      account_(std::move(other.account_)),
      series_(std::move(other.series_)) {}

BatchPool::Batch& BatchPool::Batch::operator=(Batch&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
        slab_ = std::exchange(other.slab_, nullptr);
        account_ = std::move(other.account_);
        series_ = std::move(other.series_);
    }
    return *this;
}

const uint8_t* BatchPool::Batch::data() const noexcept {
    return slab_->wire.data();
}
uint8_t* BatchPool::Batch::mutable_data() noexcept {
    return slab_->wire.data();
}
size_t BatchPool::Batch::size() const noexcept {
    return slab_->size;
}
const SeriesRegistry::Instance& BatchPool::Batch::series() const noexcept {
    return *series_;
}

void BatchPool::Batch::release() noexcept {
    if (!slab_)
        return;
    {
        const std::lock_guard<std::mutex> lock(state_->mutex);
        if (slab_->size) {
            account_->pressure.Release(slab_->charged_records, slab_->size,
                                       slab_->size);
            state_->queued_bytes -= slab_->size;
        }
        state_->free.push_back(slab_);
    }
    slab_ = nullptr;
    series_.reset();
    account_.reset();
    state_.reset();
}

thread_local BatchBuilder::Call* BatchBuilder::call_ = nullptr;

BatchBuilder::BatchBuilder(BatchPool& pool,
                           std::shared_ptr<SeriesRegistry::Instance> series,
                           Sink sink)
    : pool_(pool.state_),
      account_(std::make_shared<BatchPool::Account>(pool_->limits)),
      series_(std::move(series)),
      sink_(std::move(sink)) {
    active_.reserve(pool_->slabs.size());
}

BatchBuilder::Call::Call(BatchBuilder& builder, void* instance,
                         core::Budget budget, bool final) noexcept
    : builder_(builder),
      previous_(call_),
      instance_(instance),
      budget_(budget),
      final_(final) {
    call_ = this;
}

BatchBuilder::Call::~Call() {
    for (const auto& batch : builder_.active_) {
        if (batch.slab_->timestamps.empty())
            continue;
        builder_.dropped_.fetch_add(batch.slab_->timestamps.size());
        builder_.dropped_pending_ = true;
    }
    builder_.active_.clear();
    if (pending_final_) {
        pending_final_.slab_->wire[24] |= kBatchFinal;
        if (builder_.dropped_pending_) {
            pending_final_.slab_->wire[24] |= kBatchDropped;
            builder_.dropped_pending_ = false;
        }
        builder_.publish(std::move(pending_final_));
    }
    call_ = previous_;
}

il_status BatchBuilder::drop(il_errc code, const char* message) noexcept {
    dropped_.fetch_add(1);
    dropped_pending_ = true;
    return error(code, message);
}

BatchBuilder::Batch* BatchBuilder::find(void* token) noexcept {
    if (!call_ || &call_->builder_ != this || !token)
        return nullptr;
    const auto it = std::find_if(
        active_.begin(), active_.end(),
        [token](const Batch& batch) { return batch.slab_->token == token; });
    return it == active_.end() ? nullptr : &*it;
}

il_status BatchBuilder::begin(void* instance, uint32_t budget,
                              void** out) noexcept {
    if (!out || !budget)
        return error(IL_ERR_INVALID_ARG, "invalid batch begin");
    *out = nullptr;
    if (!call_ || &call_->builder_ != this || call_->instance_ != instance ||
        !instance) {
        return error(IL_ERR_STATE, "batch outside instance step or stop");
    }
    if (series_->global_limit_reached()) {
        return drop(IL_ERR_BACKPRESSURE, "global series limit");
    }
    const auto limit =
        std::min({budget, call_->budget_.max_bytes - call_->bytes_written_,
                  pool_->capacity});
    if (limit < kBatchHeaderBytes)
        return drop(IL_ERR_BACKPRESSURE, "batch budget exhausted");

    BatchPool::Slab* slab;
    {
        const std::lock_guard<std::mutex> lock(pool_->mutex);
        if (account_->pressure.state() == core::BackpressureState::kPressured) {
            return drop(IL_ERR_BACKPRESSURE,
                        "instance queue above low watermark");
        }
        if (pool_->free.empty())
            return drop(IL_ERR_BACKPRESSURE, "batch slab pool exhausted");
        slab = pool_->free.back();
        pool_->free.pop_back();
    }
    slab->timestamps.clear();
    slab->values.clear();
    slab->chunks.clear();
    slab->size = 0;
    slab->limit = limit;
    slab->projected = kBatchHeaderBytes;
    slab->charged_records = 0;
    auto token = next_batch_token.fetch_add(1, std::memory_order_relaxed);
    if (token == 0)
        token = next_batch_token.fetch_add(1, std::memory_order_relaxed);
    slab->token = reinterpret_cast<void*>(token);
    active_.push_back(Batch(pool_, slab, account_, series_));
    *out = slab->token;
    return il_ok();
}

il_status BatchBuilder::series(void* token, il_str metric, const il_str* keys,
                               const il_str* vals, uint32_t count, uint8_t type,
                               uint32_t* id) noexcept {
    if (!find(token))
        return error(IL_ERR_STATE, "invalid batch handle");
    try {
        const auto result =
            series_->series(metric, keys, vals, count, type, id);
        if (result.code() == core::StatusCode::kQuota) {
            series_overflow_.fetch_add(1);
            return drop(IL_ERR_QUOTA, result.message());
        }
        return to_abi(result);
    } catch (...) {
        return error(IL_ERR_INTERNAL, "series registration failed");
    }
}

il_status BatchBuilder::append(void* token, uint32_t id, uint64_t ts,
                               uint8_t type, const uint64_t* values,
                               uint32_t words) noexcept {
    const auto batch = find(token);
    if (!batch)
        return error(IL_ERR_STATE, "invalid batch handle");
    auto& slab = *batch->slab_;
    const bool extend =
        !slab.chunks.empty() && slab.chunks.back().series_id == id;
    if (extend) {
        const auto& chunk = slab.chunks.back();
        if (chunk.value_type != type || chunk.value_words != words) {
            return error(IL_ERR_INVALID_ARG,
                         "sample type or width conflicts with series");
        }
    } else {
        const auto* entry = series_->find(id);
        if (!entry || type != entry->value_type ||
            (type == IL_TYPE_HISTOGRAM &&
             words != entry->bucket_bounds.size())) {
            return error(IL_ERR_INVALID_ARG,
                         "sample type or width conflicts with series");
        }
    }
    if (!values || !words)
        return error(IL_ERR_INVALID_ARG, "missing sample values");

    constexpr auto encoding = TimestampEncoding::kDeltaUs;
    const uint32_t count = extend ? slab.chunks.back().count : 0;
    const auto previous =
        extend ? Codec::chunk_bytes(count, words, encoding) : 0;
    const auto next = Codec::chunk_bytes(count + 1, words, encoding);
    if (next > slab.limit || slab.projected - previous + next > slab.limit) {
        return drop(IL_ERR_BACKPRESSURE, "batch byte limit");
    }
    if (!extend) {
        slab.chunks.push_back({id, type, 0, words,
                               slab.timestamps.data() + slab.timestamps.size(),
                               slab.values.data() + slab.values.size()});
    }
    slab.timestamps.push_back(ts);
    slab.values.insert(slab.values.end(), values, values + words);
    ++slab.chunks.back().count;
    slab.projected += next - previous;
    return il_ok();
}

il_status BatchBuilder::append_event(void* token) noexcept {
    if (!find(token))
        return error(IL_ERR_STATE, "invalid batch handle");
    return error(IL_ERR_UNSUPPORTED, "plugin events are reserved in v1.0");
}

// Note:.agents/notes/implemented/architecture/2026-11-26-adr-010-host-owned-batch-arena.md
il_status BatchBuilder::commit(void* token) noexcept {
    auto* active = find(token);
    if (!active)
        return error(IL_ERR_STATE, "invalid batch handle");
    Batch batch = std::move(*active);
    *active = std::move(active_.back());
    active_.pop_back();
    auto& slab = *batch.slab_;

    const auto reject = [this, &slab](const char* reason) {
        dropped_.fetch_add(std::max(size_t{1}, slab.timestamps.size()));
        dropped_pending_ = true;
        return error(IL_ERR_BACKPRESSURE, reason);
    };
    if (slab.projected > call_->budget_.max_bytes - call_->bytes_written_) {
        return reject("step byte limit");
    }
    size_t written;
    const auto encoded = Codec::encode(slab.chunks.data(), slab.chunks.size(),
                                       dropped_pending_ ? kBatchDropped : 0,
                                       slab.wire.data(), slab.limit, &written);
    if (!encoded.ok()) {
        dropped_.fetch_add(slab.timestamps.size());
        dropped_pending_ = !slab.timestamps.empty() || dropped_pending_;
        return to_abi(encoded);
    }
    {
        const std::lock_guard<std::mutex> lock(pool_->mutex);
        if (written > pool_->limits.max_global_bytes - pool_->queued_bytes) {
            return reject("global queue byte limit");
        }
        const auto admitted = account_->pressure.TryAcquire(
            slab.timestamps.size(), written, written);
        if (!admitted.ok())
            return reject(admitted.message());
        slab.size = written;
        slab.charged_records = slab.timestamps.size();
        pool_->queued_bytes += written;
    }
    call_->bytes_written_ += written;
    dropped_pending_ = false;
    if (call_->final_) {
        const bool published =
            !call_->pending_final_ || publish(std::move(call_->pending_final_));
        call_->pending_final_ = std::move(batch);
        if (!published)
            return error(IL_ERR_INTERNAL, "batch sink failed");
    } else if (!publish(std::move(batch))) {
        return error(IL_ERR_INTERNAL, "batch sink failed");
    }
    return il_ok();
}

bool BatchBuilder::publish(Batch batch) noexcept {
    const auto records = batch.slab_->charged_records;
    try {
        sink_(std::move(batch));
        return true;
    } catch (...) {
        dropped_.fetch_add(std::max(uint64_t{1}, records));
        dropped_pending_ = true;
        return false;
    }
}

void BatchBuilder::abort(void* token) noexcept {
    if (auto* batch = find(token)) {
        const auto records = batch->slab_->timestamps.size();
        dropped_.fetch_add(records);
        dropped_pending_ = dropped_pending_ || records != 0;
        *batch = std::move(active_.back());
        active_.pop_back();
    }
}

}  // namespace illuminator::data
