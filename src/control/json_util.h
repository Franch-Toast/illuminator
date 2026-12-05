#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <string>
namespace illuminator::control {
using Json = nlohmann::json;
uint64_t epoch_ns();
uint64_t steady_ns();
std::string timestamp();
Json parse_json(const std::string& text, Json fallback = Json::object());
Json config_defaults(const Json& schema);
}  // namespace illuminator::control
