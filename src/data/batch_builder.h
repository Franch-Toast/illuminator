#ifndef ILLUMINATOR_SRC_DATA_BATCH_BUILDER_H_
#define ILLUMINATOR_SRC_DATA_BATCH_BUILDER_H_

#include <functional>
#include <memory>

#include "src/core/backpressure.h"
#include "src/core/budget.h"
#include "src/data/codec.h"
#include "src/data/series_registry.h"

namespace illuminator::data {

class BatchPool {
    struct Slab;
    struct State;
    struct Account;
    friend class BatchBuilder;

   public:
    // A committed batch has no dependency on the plugin or its code mapping.
    class Batch {
       public:
        Batch() = default;
        ~Batch();
        Batch(Batch&& other) noexcept;
        Batch& operator=(Batch&& other) noexcept;
        Batch(const Batch&) = delete;
        Batch& operator=(const Batch&) = delete;

        const uint8_t* data() const noexcept;
        // L1 may normalize timestamps only before publishing this batch. Never
        // mutate after sharing a const Batch with a reader or WS session.
        uint8_t* mutable_data() noexcept;
        size_t size() const noexcept;
        const SeriesRegistry::Instance& series() const noexcept;
        explicit operator bool() const noexcept { return slab_ != nullptr; }

       private:
        friend class BatchBuilder;
        Batch(std::shared_ptr<State> state, Slab* slab,
              std::shared_ptr<Account> account,
              std::shared_ptr<SeriesRegistry::Instance> series) noexcept;
        void release() noexcept;

        std::shared_ptr<State> state_;
        Slab* slab_ = nullptr;
        std::shared_ptr<Account> account_;
        std::shared_ptr<SeriesRegistry::Instance> series_;
    };

    explicit BatchPool(size_t slab_count = 64, uint32_t slab_bytes = 64 * 1024,
                       core::BackpressureLimits limits = {});
    size_t checked_out() const noexcept;

   private:
    std::shared_ptr<State> state_;
};

class BatchBuilder {
   public:
    using Batch = BatchPool::Batch;
    using Sink = std::function<void(Batch)>;

    // The sink takes ownership on the calling lane and should enqueue for
    // worker consumption.
    BatchBuilder(BatchPool& pool,
                 std::shared_ptr<SeriesRegistry::Instance> series, Sink sink);
    ~BatchBuilder() = default;
    BatchBuilder(const BatchBuilder&) = delete;
    BatchBuilder& operator=(const BatchBuilder&) = delete;

    class Call {
       public:
        Call(BatchBuilder& builder, void* instance, core::Budget budget,
             bool final = false) noexcept;
        ~Call();
        Call(const Call&) = delete;
        Call& operator=(const Call&) = delete;

        uint32_t bytes_written() const noexcept { return bytes_written_; }

       private:
        friend class BatchBuilder;
        BatchBuilder& builder_;
        Call* previous_;
        void* instance_;
        core::Budget budget_;
        bool final_;
        uint32_t bytes_written_ = 0;
        Batch pending_final_;
    };

    // Installs the batch callbacks, preserving ctx and the non-batch services.
    // get_builder maps ctx to this instance's builder and must be noexcept.
    template <BatchBuilder* (*get_builder)(void*) noexcept>
    static void install(il_host_v1& host) noexcept {
        host.batch_begin = [](void* ctx, void* inst, uint32_t limit,
                              void** out) {
            return get_builder(ctx)->begin(inst, limit, out);
        };
        host.batch_series = [](void* ctx, void* batch, il_str metric,
                               const il_str* keys, const il_str* vals,
                               uint32_t count, uint8_t type, uint32_t* id) {
            return get_builder(ctx)->series(batch, metric, keys, vals, count,
                                            type, id);
        };
        host.batch_append_counter = [](void* ctx, void* batch, uint32_t id,
                                       uint64_t ts, uint64_t v) {
            return get_builder(ctx)->append(batch, id, ts, IL_TYPE_COUNTER, &v,
                                            1);
        };
        host.batch_append_gauge = [](void* ctx, void* batch, uint32_t id,
                                     uint64_t ts, double v) {
            const auto bits = Codec::gauge_bits(v);
            return get_builder(ctx)->append(batch, id, ts, IL_TYPE_GAUGE, &bits,
                                            1);
        };
        host.batch_append_hist = [](void* ctx, void* batch, uint32_t id,
                                    uint64_t ts, const uint64_t* values,
                                    uint32_t count) {
            return get_builder(ctx)->append(batch, id, ts, IL_TYPE_HISTOGRAM,
                                            values, count);
        };
        host.batch_append_event = [](void* ctx, void* batch, uint64_t, il_str,
                                     const il_str*, const il_str*, uint32_t,
                                     double, int32_t) {
            return get_builder(ctx)->append_event(batch);
        };
        host.batch_commit = [](void* ctx, void* batch) {
            return get_builder(ctx)->commit(batch);
        };
        host.batch_abort = [](void* ctx, void* batch) {
            get_builder(ctx)->abort(batch);
        };
    }

    uint64_t dropped() const noexcept { return dropped_.load(); }
    uint64_t series_overflow() const noexcept {
        return series_overflow_.load();
    }

    // Management only, after the instance's last step or stop call has
    // returned.
    void detach_series() noexcept { series_.reset(); }

   private:
    il_status begin(void* instance, uint32_t budget, void** out) noexcept;
    il_status series(void* batch, il_str metric, const il_str* keys,
                     const il_str* vals, uint32_t count, uint8_t type,
                     uint32_t* id) noexcept;
    il_status append(void* batch, uint32_t id, uint64_t ts, uint8_t type,
                     const uint64_t* values, uint32_t words) noexcept;
    il_status append_event(void* batch) noexcept;
    il_status commit(void* batch) noexcept;
    void abort(void* batch) noexcept;
    Batch* find(void* batch) noexcept;
    bool publish(Batch batch) noexcept;
    il_status drop(il_errc code, const char* message) noexcept;

    static thread_local Call* call_;
    std::shared_ptr<BatchPool::State> pool_;
    std::shared_ptr<BatchPool::Account> account_;
    std::shared_ptr<SeriesRegistry::Instance> series_;
    Sink sink_;
    std::vector<Batch> active_;
    std::atomic<uint64_t> series_overflow_{0};
    std::atomic<uint64_t> dropped_{0};
    bool dropped_pending_ = false;
};

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_BATCH_BUILDER_H_
