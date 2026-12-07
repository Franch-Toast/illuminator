#ifndef ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_
#define ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_

#include <string_view>
#include <nlohmann/json.hpp>

#include "src/data/series_registry.h"

namespace illuminator::plugin {

bool valid_json(std::string_view text);
struct Error {
    std::string path;
    std::string message;
};
// Validates only the explicitly supported JSON Schema subset. Unknown
// constraints fail closed; annotation keywords carry no validation semantics.
bool validate_config(const nlohmann::json& schema, const nlohmann::json& config,
                     std::vector<Error>* errors);
bool parse_metric_schema(std::string_view text,
                         std::vector<data::MetricSchema>* metrics);

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_
