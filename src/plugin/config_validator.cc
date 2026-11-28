#include "src/plugin/schema.h"

#include <cmath>
#include <regex>
#include <set>

namespace illuminator::plugin {
namespace {
using J = nlohmann::json;
const std::set<std::string> keywords = {"$schema",     "$id",
                                        "$comment",    "title",
                                        "description", "default",
                                        "examples",    "deprecated",
                                        "readOnly",    "writeOnly",
                                        "type",        "required",
                                        "properties",  "additionalProperties",
                                        "enum",        "const",
                                        "oneOf",       "minimum",
                                        "maximum",     "multipleOf",
                                        "minLength",   "maxLength",
                                        "pattern",     "items",
                                        "minItems",    "maxItems"};
void fail(std::vector<Error>& out, const std::string& path,
          std::string message) {
    if (out.size() < 64)
        out.push_back({path, std::move(message)});
}
bool type(const J& value, const std::string& name) {
    if (name == "object")
        return value.is_object();
    if (name == "array")
        return value.is_array();
    if (name == "string")
        return value.is_string();
    if (name == "number")
        return value.is_number();
    if (name == "integer")
        return value.is_number() && std::isfinite(value.get<double>()) &&
               std::floor(value.get<double>()) == value.get<double>();
    if (name == "boolean")
        return value.is_boolean();
    if (name == "null")
        return value.is_null();
    return false;
}
void walk(const J& schema, const J& value, const std::string& path,
          std::vector<Error>& errors, unsigned depth) {
    if (depth > 32) {
        fail(errors, path, "schema nesting exceeds 32");
        return;
    }
    if (schema.is_boolean()) {
        if (!schema.get<bool>())
            fail(errors, path, "disallowed value");
        return;
    }
    if (!schema.is_object()) {
        fail(errors, path, "invalid schema");
        return;
    }
    for (auto it = schema.begin(); it != schema.end(); ++it)
        if (!keywords.count(it.key()))
            fail(errors, path, "unsupported schema keyword: " + it.key());
    if (schema.contains("type")) {
        bool matches = false;
        if (schema["type"].is_string())
            matches = type(value, schema["type"].get<std::string>());
        else if (schema["type"].is_array())
            for (const auto& t : schema["type"])
                if (t.is_string())
                    matches |= type(value, t.get<std::string>());
        if (!matches) {
            fail(errors, path, "type mismatch");
            return;
        }
    }
    if (schema.contains("const") && value != schema["const"])
        fail(errors, path, "must match const");
    if (schema.contains("enum")) {
        const auto& e = schema["enum"];
        if (!e.is_array() || std::find(e.begin(), e.end(), value) == e.end())
            fail(errors, path, "not in enum");
    }
    if (schema.contains("oneOf")) {
        size_t matches = 0;
        if (!schema["oneOf"].is_array())
            fail(errors, path, "invalid oneOf");
        else {
            for (const auto& choice : schema["oneOf"]) {
                std::vector<Error> local;
                walk(choice, value, path, local, depth + 1);
                matches += local.empty();
            }
            if (matches != 1)
                fail(errors, path, "must match exactly one choice");
        }
    }
    if (value.is_number()) {
        const double v = value.get<double>();
        if (!std::isfinite(v))
            fail(errors, path, "number must be finite");
        if (schema.contains("minimum") && v < schema["minimum"].get<double>())
            fail(errors, path, "below minimum");
        if (schema.contains("maximum") && v > schema["maximum"].get<double>())
            fail(errors, path, "above maximum");
        if (schema.contains("multipleOf")) {
            const auto unit = schema["multipleOf"].get<double>();
            const auto ratio = v / unit;
            if (!(unit > 0) || !std::isfinite(ratio) ||
                std::abs(ratio - std::round(ratio)) > 1e-9)
                fail(errors, path, "not a multipleOf");
        }
    }
    if (value.is_string()) {
        const auto& s = value.get_ref<const std::string&>();
        size_t chars = 0;
        for (unsigned char c : s)
            chars += (c & 0xc0) != 0x80;
        if (schema.contains("minLength") &&
            chars < schema["minLength"].get<size_t>())
            fail(errors, path, "string too short");
        if (schema.contains("maxLength") &&
            chars > schema["maxLength"].get<size_t>())
            fail(errors, path, "string too long");
        if (schema.contains("pattern") &&
            !std::regex_search(
                s, std::regex(schema["pattern"].get<std::string>())))
            fail(errors, path, "pattern mismatch");
    }
    if (value.is_array()) {
        if (schema.contains("minItems") &&
            value.size() < schema["minItems"].get<size_t>())
            fail(errors, path, "too few items");
        if (schema.contains("maxItems") &&
            value.size() > schema["maxItems"].get<size_t>())
            fail(errors, path, "too many items");
        if (schema.contains("items"))
            for (size_t i = 0; i < value.size(); ++i)
                walk(schema["items"], value[i], path + "/" + std::to_string(i),
                     errors, depth + 1);
    }
    if (value.is_object()) {
        if (schema.contains("required"))
            for (const auto& key : schema["required"])
                if (!value.contains(key.get<std::string>()))
                    fail(errors, path + "/" + key.get<std::string>(),
                         "required field");
        const auto props = schema.value("properties", J::object());
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (props.contains(it.key()))
                walk(props[it.key()], it.value(), path + "/" + it.key(), errors,
                     depth + 1);
            else if (schema.contains("additionalProperties")) {
                const auto& extra = schema["additionalProperties"];
                if (extra == false)
                    fail(errors, path + "/" + it.key(), "additional property");
                else if (extra.is_object())
                    walk(extra, it.value(), path + "/" + it.key(), errors,
                         depth + 1);
            }
        }
    }
}
}  // namespace
bool validate_config(const J& schema, const J& config,
                     std::vector<Error>* errors) {
    std::vector<Error> local;
    try {
        walk(schema, config, "", local, 0);
    } catch (const std::exception&) {
        fail(local, "", "invalid or unsupported schema");
    }
    const bool valid = local.empty();
    if (errors)
        *errors = std::move(local);
    return valid;
}
}  // namespace illuminator::plugin
