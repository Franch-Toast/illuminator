#ifndef ILLUMINATOR_SRC_CORE_BUDGET_H_
#define ILLUMINATOR_SRC_CORE_BUDGET_H_

#include <cstdint>

namespace illuminator::core {

struct Budget {
    uint32_t max_step_us = 300;
    uint32_t max_bytes = 64 * 1024;
};

}  // namespace illuminator::core

#endif  // ILLUMINATOR_SRC_CORE_BUDGET_H_
