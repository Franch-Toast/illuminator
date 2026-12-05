#pragma once

#include "src/control/commands.h"

namespace illuminator::control {

Json operation_json(const Operation& operation);
Json error_json(const std::optional<OperationError>& error);

}  // namespace illuminator::control
