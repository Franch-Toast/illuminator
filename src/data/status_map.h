#ifndef ILLUMINATOR_SRC_DATA_STATUS_MAP_H_
#define ILLUMINATOR_SRC_DATA_STATUS_MAP_H_

#include <string_view>

#include "src/core/status.h"

namespace illuminator::data {

inline il_str to_abi(std::string_view value) noexcept {
    return {value.data(), value.size()};
}

inline std::string_view from_abi(il_str value) noexcept {
    return value.data ? std::string_view(value.data, value.len)
                      : std::string_view();
}

inline il_status to_abi(core::Status status) noexcept {
    return {static_cast<il_errc>(status.code()), to_abi(status.message())};
}

inline core::Status from_abi(il_errc code, const char* message) noexcept {
    if (code < IL_OK || code >= IL_ERR__MAX)
        code = IL_ERR_INTERNAL;
    return core::Status::Error(static_cast<core::StatusCode>(code), message);
}

}  // namespace illuminator::data

#endif  // ILLUMINATOR_SRC_DATA_STATUS_MAP_H_
