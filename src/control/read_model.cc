#include "src/control/read_model.h"

namespace illuminator::control {

Json error_json(const std::optional<OperationError>& error) {
    return error ? Json{{"code", error->code}, {"message", error->message}}
                 : Json(nullptr);
}

Json operation_json(const Operation& op) {
    Json result = {{"id", op.id},
                   {"kind", kind_name(op.kind)},
                   {"target", op.target},
                   {"state", state_name(op.state)},
                   {"from_rev", op.from_rev},
                   {"to_rev", op.to_rev},
                   {"created_at", op.created_at},
                   {"idempotency_key", op.idempotency_key}};
    if (!op.started_at.empty())
        result["started_at"] = op.started_at;
    if (!op.finished_at.empty())
        result["finished_at"] = op.finished_at;
    if (!op.completed_at.empty())
        result["completed_at"] = op.completed_at;
    if (op.error)
        result["error"] = error_json(op.error);
    if (op.completion_error)
        result["completion_error"] = error_json(op.completion_error);
    if (op.execution_pending)
        result["execution_pending"] = *op.execution_pending;
    return result;
}

}  // namespace illuminator::control
