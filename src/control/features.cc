#include "src/control/features.h"

namespace illuminator::control {

std::optional<OperationError> Feature::check(const Command& command) const {
    if (command.expected_revision && *command.expected_revision != revision)
        return OperationError{"revision_conflict",
                              "revision changed before execution"};
    if (command.kind == CommandKind::kEnableFeature && instance_id)
        return OperationError{"conflict", "feature already owns an instance"};
    if ((command.kind == CommandKind::kEnableFeature ||
         command.kind == CommandKind::kUpdateFeature) &&
        !command.config)
        return OperationError{"config", "config is required"};
    return {};
}

void Feature::request(const Json& value, uint64_t next) {
    desired_config = value;
    desired_revision = next;
}

void Feature::apply(const Json& value, uint64_t next) {
    config = value;
    revision = next;
}

void Feature::detach() {
    instance_id.reset();
    desired_enabled = false;
}

void Feature::purge_config() {
    config.reset();
    desired_config.reset();
    desired_revision = revision;
}

std::string feature_instance_id(const std::string& id,
                                const std::set<std::string>& occupied) {
    if (!occupied.count(id))
        return id;
    // 备用 ID 仍符合实例 API 的长度限制。
    const auto base = "feature-" + id.substr(0, 100);
    auto candidate = base;
    for (size_t suffix = 2; occupied.count(candidate); ++suffix)
        candidate = base + "-" + std::to_string(suffix);
    return candidate;
}

std::optional<uint8_t> priority_band(const Json& value) {
    if (value.is_number_integer() && value >= 0 && value <= 3)
        return value.get<uint8_t>();
    if (value == "control")
        return 0;
    if (value == "realtime")
        return 1;
    if (value == "normal")
        return 2;
    if (value == "background")
        return 3;
    return {};
}

Json merge_config(Json base, const Json& patch) {
    if (base.is_object() && patch.is_object()) {
        base.update(patch);
        return base;
    }
    return patch;
}

}  // namespace illuminator::control
