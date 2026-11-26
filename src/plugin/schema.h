#ifndef ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_
#define ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_

#include <string_view>

#include "src/data/series_registry.h"

namespace illuminator::plugin {

bool valid_json(std::string_view text);
bool parse_metric_schema(std::string_view text,
                         std::vector<data::MetricSchema>* metrics);

}  // namespace illuminator::plugin

#endif  // ILLUMINATOR_SRC_PLUGIN_SCHEMA_H_
