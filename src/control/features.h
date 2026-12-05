#pragma once

#include "src/control/commands.h"
#include <set>

namespace illuminator::control {

struct Feature {
    // 最近一次生效配置与版本在实例销毁后继续保留。
    std::optional<Json> config;
    uint64_t revision = 0;
    std::optional<Json> desired_config;
    uint64_t desired_revision = 0;
    std::optional<std::string> instance_id;
    std::optional<OperationError> error;
    bool desired_enabled = false;

    std::optional<OperationError> check(const Command& command) const;
    void request(const Json& config, uint64_t revision);
    void apply(const Json& config, uint64_t revision);
    void detach();
    void purge_config();
};

std::string feature_instance_id(const std::string& feature_id,
                                const std::set<std::string>& occupied);
std::optional<uint8_t> priority_band(const Json& value);
Json merge_config(Json base, const Json& patch);

}  // namespace illuminator::control
