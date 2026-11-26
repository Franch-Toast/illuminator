#include "src/plugin/host_services.h"

#include "src/core/logging.h"
#include "src/data/status_map.h"

namespace illuminator::plugin {

HostServices::HostServices(
    core::Clock& clock, data::BatchPool& pool,
    std::shared_ptr<data::SeriesRegistry::Instance> series, Hooks hooks)
    : clock_(clock),
      id_(series->id()),
      hooks_(std::move(hooks)),
      builder_(pool, std::move(series), std::move(hooks_.batch)) {
    abi_.struct_size = sizeof(abi_);
    abi_.abi_minor = IL_ABI_MINOR;
    abi_.ctx = this;
    abi_.log = [](void* ctx, int32_t level, il_str msg) noexcept {
        if (level < IL_LOG_TRACE || level > IL_LOG_CRITICAL)
            return;
        try {
            core::Log(static_cast<core::LogLevel>(level), "instance {}: {}",
                      self(ctx).id_, data::from_abi(msg));
        } catch (...) {
            // Logging cannot unwind a C ABI callback.
        }
    };
    data::BatchBuilder::install<get_builder>(abi_);
    abi_.now_ns = [](void* ctx) noexcept { return self(ctx).clock_.NowNs(); };
    abi_.wakeup = [](void*, void*) noexcept {};
    abi_.cancel_all = [](void* ctx, void* instance) noexcept {
        auto& host = self(ctx);
        if (instance && host.instance_.load() == instance)
            host.cancel_all();
    };
    abi_.notify = [](void* ctx, void* instance, int32_t severity, il_str code,
                     il_str message) noexcept {
        auto& host = self(ctx);
        if (instance && host.instance_.load() == instance)
            host.notify(severity, code, message);
    };
}

void HostServices::notify(int32_t severity, il_str code,
                          il_str message) noexcept {
    if (severity < IL_SEV_INFO || severity > IL_SEV_ERROR ||
        (code.len && !code.data) || (message.len && !message.data)) {
        return;
    }
    try {
        if (hooks_.notify) {
            hooks_.notify({id_, clock_.NowNs(), severity,
                           std::string(data::from_abi(code)),
                           std::string(data::from_abi(message))});
        } else {
            constexpr core::LogLevel levels[] = {
                spdlog::level::info, spdlog::level::warn, spdlog::level::err};
            core::Log(levels[severity], "instance {}: {} {}", id_,
                      data::from_abi(code), data::from_abi(message));
        }
    } catch (...) {
    }
}

void HostServices::suspend() noexcept {
    try {
        if (hooks_.suspend)
            hooks_.suspend(id_);
    } catch (...) {
        notify(IL_SEV_ERROR, data::to_abi("suspend_failed"), {});
    }
}

bool HostServices::cancel_all() noexcept {
    const std::lock_guard<std::mutex> lock(cancel_mutex_);
    if (cancelled())
        return true;
    try {
        cancelled_.store(!hooks_.cancel_all || hooks_.cancel_all(id_));
    } catch (...) {
        return false;
    }
    return cancelled();
}

}  // namespace illuminator::plugin
