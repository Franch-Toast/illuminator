#ifndef ILLUMINATOR_SRC_TESTKIT_FAKE_HOST_H_
#define ILLUMINATOR_SRC_TESTKIT_FAKE_HOST_H_

#include <atomic>
#include <cstdint>

#include "src/abi/il_plugin.h"

namespace illuminator::testkit {

class FakeHost {
   public:
    FakeHost() noexcept;
    const il_host_v1* api() const noexcept { return &api_; }
    uint64_t notification_count() const noexcept {
        return notification_count_.load();
    }
    uint64_t log_count() const noexcept { return log_count_.load(); }
    uint32_t committed_batches() const noexcept {
        return committed_batches_.load();
    }

   private:
    struct Batch {
        uint32_t max_bytes = 0;
        uint32_t used_bytes = 0;
        bool active = false;
    };

    static void Log(void* context, int32_t level, il_str message);
    static il_status BatchBegin(void* context, void* instance,
                                uint32_t max_bytes, void** out_batch);
    static il_status BatchSeries(void* context, void* batch, il_str metric,
                                 const il_str* keys, const il_str* values,
                                 uint32_t n_keys, uint8_t value_type,
                                 uint32_t* out_series_id);
    static il_status Append(void* context, void* batch, uint32_t bytes);
    static il_status AppendCounter(void* context, void* batch,
                                   uint32_t series_id, uint64_t ts_ns,
                                   uint64_t value);
    static il_status AppendGauge(void* context, void* batch, uint32_t series_id,
                                 uint64_t ts_ns, double value);
    static il_status AppendHistogram(void* context, void* batch,
                                     uint32_t series_id, uint64_t ts_ns,
                                     const uint64_t* counts,
                                     uint32_t n_buckets);
    static il_status AppendEvent(void* context, void* batch, uint64_t ts_ns,
                                 il_str name, const il_str* keys,
                                 const il_str* values, uint32_t n_keys,
                                 double value, int32_t has_value);
    static il_status Commit(void* context, void* batch);
    static void Abort(void* context, void* batch);
    static uint64_t Now(void* context);
    static void Wakeup(void* context, void* instance);
    static void CancelAll(void* context, void* instance);
    static void Notify(void* context, void* instance, int32_t severity,
                       il_str code, il_str message);

    il_host_v1 api_{};
    Batch batch_{};
    uint32_t next_series_id_ = 1;
    std::atomic<uint32_t> committed_batches_{0};
    std::atomic<uint64_t> notification_count_{0};
    std::atomic<uint64_t> log_count_{0};
};

}  // namespace illuminator::testkit

#endif  // ILLUMINATOR_SRC_TESTKIT_FAKE_HOST_H_
