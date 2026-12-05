#ifndef ILLUMINATOR_SRC_CORE_STATUS_H_
#define ILLUMINATOR_SRC_CORE_STATUS_H_

#include "src/abi/il_plugin.h"

namespace illuminator::core {

enum class StatusCode : il_errc {
    kOk = IL_OK,
    kInvalidArgument = IL_ERR_INVALID_ARG,
    kUnimplemented = IL_ERR_UNSUPPORTED,
    kConfiguration = IL_ERR_CONFIG,
    kState = IL_ERR_STATE,
    kIo = IL_ERR_IO,
    kPermission = IL_ERR_PERMISSION,
    kBackpressure = IL_ERR_BACKPRESSURE,
    kTimeout = IL_ERR_TIMEOUT,
    kQuota = IL_ERR_QUOTA,
    kInternal = IL_ERR_INTERNAL,
    kRevisionConflict = -1000,  // 宿主控制面错误，不经插件 ABI。
};

class [[nodiscard]] Status {
   public:
    static Status Ok() noexcept { return Status(StatusCode::kOk, ""); }
    static Status Error(StatusCode code, const char* message) noexcept {
        return Status(code, message);
    }

    bool ok() const noexcept { return code_ == StatusCode::kOk; }
    StatusCode code() const noexcept { return code_; }
    const char* message() const noexcept { return message_; }

   private:
    Status(StatusCode code, const char* message) noexcept
        : code_(code), message_(message) {}

    StatusCode code_;
    const char* message_;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_STATUS_H_
