#include "src/control/json_util.h"
#include <chrono>
#include <ctime>
#include <cstdio>
namespace illuminator::control {
uint64_t epoch_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
uint64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
std::string timestamp() {
    const auto ns = epoch_ns();
    const std::time_t t = ns / 1000000000;
    std::tm tm{};
    gmtime_r(&t, &tm);
    char head[32];
    std::strftime(head, sizeof(head), "%Y-%m-%dT%H:%M:%S", &tm);
    char out[48];
    std::snprintf(out, sizeof(out), "%s.%03uZ", head,
                  unsigned(ns / 1000000 % 1000));
    return out;
}
Json parse_json(const std::string& text, Json fallback) {
    auto j = Json::parse(text, nullptr, false);
    return j.is_discarded() ? fallback : j;
}
Json config_defaults(const Json& schema) {
    if (schema.contains("default"))
        return schema["default"];
    Json result = Json::object();
    if (schema.contains("properties") && schema["properties"].is_object())
        for (auto it = schema["properties"].begin();
             it != schema["properties"].end(); ++it)
            if (it.value().contains("default"))
                result[it.key()] = it.value()["default"];
    return result;
}
}  // namespace illuminator::control
