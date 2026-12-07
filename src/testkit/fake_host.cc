#include "src/testkit/fake_host.h"

#include <string.h>
#include <time.h>

namespace illuminator::testkit {

namespace {
il_status Error(il_errc code, const char* message) {
    return il_status{code, il_str{message, strlen(message)}};
}
}  // namespace

FakeHost::FakeHost() noexcept {
    api_.struct_size = sizeof(api_);
    api_.abi_minor = IL_ABI_MINOR;
    api_.ctx = this;
    api_.log = &FakeHost::Log;
    api_.batch_begin = &FakeHost::BatchBegin;
    api_.batch_series = &FakeHost::BatchSeries;
    api_.batch_append_counter = &FakeHost::AppendCounter;
    api_.batch_append_gauge = &FakeHost::AppendGauge;
    api_.batch_append_hist = &FakeHost::AppendHistogram;
    api_.batch_append_event = &FakeHost::AppendEvent;
    api_.batch_commit = &FakeHost::Commit;
    api_.batch_abort = &FakeHost::Abort;
    api_.now_ns = &FakeHost::Now;
    api_.wakeup = &FakeHost::Wakeup;
    api_.cancel_all = &FakeHost::CancelAll;
    api_.notify = &FakeHost::Notify;
}

void FakeHost::Log(void* context, int32_t level, il_str message) {
    (void)level;
    (void)message;
    ++static_cast<FakeHost*>(context)->log_count_;
}

il_status FakeHost::BatchBegin(void* context, void* instance,
                               uint32_t max_bytes, void** out_batch) {
    (void)instance;
    auto* host = static_cast<FakeHost*>(context);
    if (out_batch == nullptr || host->batch_.active) {
        return Error(IL_ERR_STATE, "batch unavailable");
    }
    host->batch_ = Batch{max_bytes, 0, true};
    *out_batch = &host->batch_;
    return il_ok();
}

il_status FakeHost::BatchSeries(void* context, void* batch, il_str metric,
                                const il_str* keys, const il_str* values,
                                uint32_t n_keys, uint8_t value_type,
                                uint32_t* out_series_id) {
    (void)metric;
    (void)keys;
    (void)values;
    (void)n_keys;
    (void)value_type;
    if (batch == nullptr || !static_cast<Batch*>(batch)->active ||
        out_series_id == nullptr) {
        return Error(IL_ERR_STATE, "batch is not active");
    }
    auto* host = static_cast<FakeHost*>(context);
    *out_series_id = host->next_series_id_++;
    return Append(context, batch, 16);
}

il_status FakeHost::Append(void* context, void* batch, uint32_t bytes) {
    (void)context;
    if (batch == nullptr || !static_cast<Batch*>(batch)->active) {
        return Error(IL_ERR_STATE, "batch is not active");
    }
    auto* target = static_cast<Batch*>(batch);
    if (bytes > target->max_bytes - target->used_bytes) {
        return Error(IL_ERR_BACKPRESSURE, "batch is full");
    }
    target->used_bytes += bytes;
    return il_ok();
}

il_status FakeHost::AppendCounter(void* context, void* batch,
                                  uint32_t series_id, uint64_t ts_ns,
                                  uint64_t value) {
    (void)series_id;
    (void)ts_ns;
    (void)value;
    return Append(context, batch, sizeof(value) + sizeof(ts_ns));
}

il_status FakeHost::AppendGauge(void* context, void* batch, uint32_t series_id,
                                uint64_t ts_ns, double value) {
    (void)series_id;
    (void)ts_ns;
    (void)value;
    return Append(context, batch, sizeof(value) + sizeof(ts_ns));
}

il_status FakeHost::AppendHistogram(void* context, void* batch,
                                    uint32_t series_id, uint64_t ts_ns,
                                    const uint64_t* counts,
                                    uint32_t n_buckets) {
    (void)series_id;
    (void)ts_ns;
    (void)counts;
    return Append(context, batch, n_buckets * sizeof(uint64_t));
}

il_status FakeHost::AppendEvent(void* context, void* batch, uint64_t ts_ns,
                                il_str name, const il_str* keys,
                                const il_str* values, uint32_t n_keys,
                                double value, int32_t has_value) {
    (void)ts_ns;
    (void)name;
    (void)keys;
    (void)values;
    (void)value;
    (void)has_value;
    return Append(context, batch, 32 + n_keys * 16);
}

il_status FakeHost::Commit(void* context, void* batch) {
    auto* host = static_cast<FakeHost*>(context);
    if (batch == nullptr || batch != &host->batch_ || !host->batch_.active) {
        return Error(IL_ERR_STATE, "batch is not active");
    }
    host->batch_.active = false;
    ++host->committed_batches_;
    return il_ok();
}

void FakeHost::Abort(void* context, void* batch) {
    auto* host = static_cast<FakeHost*>(context);
    if (batch == &host->batch_)
        host->batch_.active = false;
}

uint64_t FakeHost::Now(void* context) {
    (void)context;
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        return 0;
    return static_cast<uint64_t>(value.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(value.tv_nsec);
}

void FakeHost::Wakeup(void* context, void* instance) {
    (void)context;
    (void)instance;
}

void FakeHost::CancelAll(void* context, void* instance) {
    (void)context;
    (void)instance;
}

void FakeHost::Notify(void* context, void* instance, int32_t severity,
                      il_str code, il_str message) {
    (void)instance;
    (void)severity;
    (void)code;
    (void)message;
    ++static_cast<FakeHost*>(context)->notification_count_;
}

}  // namespace illuminator::testkit
