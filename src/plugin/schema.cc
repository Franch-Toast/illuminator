#include "src/plugin/schema.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <locale>
#include <sstream>

namespace illuminator::plugin {
namespace {

struct Json {
    char type = 0;
    std::string scalar;
    std::vector<std::pair<std::string, Json>> children;

    const Json* get(std::string_view key) const {
        const auto it =
            std::find_if(children.begin(), children.end(),
                         [key](const auto& item) { return item.first == key; });
        return it == children.end() ? nullptr : &it->second;
    }
};

class Parser {
   public:
    explicit Parser(std::string_view text) : text_(text) {}

    bool parse(Json& root) {
        if (!value(root, 0))
            return false;
        whitespace();
        return text_.empty();
    }

   private:
    void whitespace() {
        while (!text_.empty() && std::string_view(" \n\r\t").find(
                                     text_.front()) != std::string_view::npos) {
            text_.remove_prefix(1);
        }
    }

    char peek() const { return text_.empty() ? '\0' : text_.front(); }

    bool take(char symbol) {
        if (text_.empty() || text_.front() != symbol)
            return false;
        text_.remove_prefix(1);
        return true;
    }

    bool hex(uint32_t& result) {
        if (text_.size() < 4)
            return false;
        result = 0;
        for (char c : text_.substr(0, 4)) {
            if (c >= '0' && c <= '9') {
                result = result * 16 + c - '0';
            } else if (c >= 'a' && c <= 'f') {
                result = result * 16 + c - 'a' + 10;
            } else if (c >= 'A' && c <= 'F') {
                result = result * 16 + c - 'A' + 10;
            } else {
                return false;
            }
        }
        text_.remove_prefix(4);
        return true;
    }

    bool unicode(std::string& result) {
        uint32_t code;
        if (!hex(code))
            return false;
        if (code >= 0xd800 && code <= 0xdbff) {
            uint32_t low;
            if (!take('\\') || !take('u') || !hex(low) || low < 0xdc00 ||
                low > 0xdfff) {
                return false;
            }
            code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
        } else if (code >= 0xdc00 && code <= 0xdfff) {
            return false;
        }
        if (code < 0x80) {
            result.push_back(static_cast<char>(code));
            return true;
        }
        const int bytes = code < 0x800 ? 2 : (code < 0x10000 ? 3 : 4);
        result.push_back(static_cast<char>((0xff << (8 - bytes)) |
                                           (code >> (6 * (bytes - 1)))));
        for (int i = bytes - 2; i >= 0; --i) {
            result.push_back(
                static_cast<char>(0x80 | ((code >> (i * 6)) & 0x3f)));
        }
        return true;
    }

    bool raw_utf8(uint8_t c, std::string& result) {
        const int count = c < 0xe0 ? 1 : (c < 0xf0 ? 2 : 3);
        if (c < 0xc2 || c > 0xf4 || text_.size() < static_cast<size_t>(count))
            return false;
        const auto first = static_cast<uint8_t>(text_.front());
        if ((c == 0xe0 && first < 0xa0) || (c == 0xed && first >= 0xa0) ||
            (c == 0xf0 && first < 0x90) || (c == 0xf4 && first >= 0x90)) {
            return false;
        }
        for (int i = 0; i < count; ++i) {
            if ((static_cast<uint8_t>(text_[i]) & 0xc0) != 0x80)
                return false;
        }
        result.push_back(static_cast<char>(c));
        result.append(text_.substr(0, count));
        text_.remove_prefix(count);
        return true;
    }

    bool string(std::string& result) {
        if (!take('"'))
            return false;
        while (!text_.empty()) {
            const auto c = static_cast<uint8_t>(text_.front());
            text_.remove_prefix(1);
            if (c == '"')
                return true;
            if (c < 0x20)
                return false;
            if (c >= 0x80) {
                if (!raw_utf8(c, result))
                    return false;
            } else if (c == '\\') {
                if (take('u')) {
                    if (!unicode(result))
                        return false;
                    continue;
                }
                const auto pos = std::string_view("\"\\/bfnrt").find(peek());
                if (pos == std::string_view::npos)
                    return false;
                result.push_back("\"\\/\b\f\n\r\t"[pos]);
                text_.remove_prefix(1);
            } else {
                result.push_back(static_cast<char>(c));
            }
        }
        return false;
    }

    bool digits() {
        const auto size = text_.size();
        while (peek() >= '0' && peek() <= '9')
            text_.remove_prefix(1);
        return size != text_.size();
    }

    bool value(Json& node, unsigned depth) {
        if (depth >= 128)
            return false;
        whitespace();
        node.type = peek();
        if (node.type == '"')
            return string(node.scalar);
        if (node.type == '{' || node.type == '[') {
            const bool object = node.type == '{';
            const char end = object ? '}' : ']';
            text_.remove_prefix(1);
            whitespace();
            if (take(end))
                return true;
            do {
                std::string key;
                if (object) {
                    whitespace();
                    if (!string(key))
                        return false;
                    whitespace();
                    if (!take(':'))
                        return false;
                }
                Json child;
                if (!value(child, depth + 1))
                    return false;
                node.children.emplace_back(std::move(key), std::move(child));
                whitespace();
            } while (take(','));
            return take(end);
        }
        for (const auto literal :
             {std::string_view("null"), std::string_view("true"),
              std::string_view("false")}) {
            if (text_.substr(0, literal.size()) != literal)
                continue;
            text_.remove_prefix(literal.size());
            return true;
        }
        const auto before = text_;
        take('-');
        if (!take('0') && !digits())
            return false;
        if (take('.') && !digits())
            return false;
        if (take('e') || take('E')) {
            if (!take('+'))
                take('-');
            if (!digits())
                return false;
        }
        node.type = '0';
        node.scalar = before.substr(0, before.size() - text_.size());
        return true;
    }

    std::string_view text_;
};

uint8_t metric_type(const std::string& type) {
    if (type == "counter")
        return IL_TYPE_COUNTER;
    if (type == "gauge")
        return IL_TYPE_GAUGE;
    if (type == "histogram")
        return IL_TYPE_HISTOGRAM;
    if (type == "event")
        return IL_TYPE_EVENT;
    if (type == "profile")
        return IL_TYPE_PROFILE;
    return 0;
}

bool bucket_bounds(const Json& buckets, std::vector<double>& bounds) {
    if (buckets.type != '[')
        return false;
    for (const auto& [key, item] : buckets.children) {
        double value;
        if (item.type == '"' && item.scalar == "+Inf") {
            value = std::numeric_limits<double>::infinity();
        } else {
            if (item.type != '0')
                return false;
            std::istringstream stream(item.scalar);
            stream.imbue(std::locale::classic());
            if (!(stream >> value) || !std::isfinite(value))
                return false;
        }
        if (!bounds.empty() && value <= bounds.back())
            return false;
        bounds.push_back(value);
    }
    return !bounds.empty();
}

}  // namespace

bool valid_json(std::string_view text) {
    Json root;
    return Parser(text).parse(root);
}

bool parse_metric_schema(std::string_view text,
                         std::vector<data::MetricSchema>* metrics) {
    Json root;
    if (!Parser(text).parse(root))
        return false;
    const auto* declarations = root.type == '[' ? &root : root.get("metrics");
    if (!declarations)
        return true;
    if (declarations->type != '[')
        return false;
    for (const auto& [key, decl] : declarations->children) {
        const auto* name = decl.get("name");
        if (!name)
            name = decl.get("metric");
        const auto* type = decl.get("type");
        const auto* unit = decl.get("unit");
        const auto* buckets = decl.get("buckets");
        if (!buckets)
            buckets = decl.get("bucket_bounds");
        if (decl.type != '{' || !name || name->type != '"' ||
            name->scalar.empty() || (type && type->type != '"') ||
            (unit && unit->type != '"')) {
            return false;
        }
        data::MetricSchema metric{name->scalar,
                                  unit ? unit->scalar : "",
                                  type ? metric_type(type->scalar) : uint8_t{0},
                                  {}};
        if ((type && !metric.value_type) ||
            (buckets && !bucket_bounds(*buckets, metric.bucket_bounds)) ||
            (metric.value_type == IL_TYPE_HISTOGRAM &&
             metric.bucket_bounds.empty()) ||
            std::any_of(metrics->begin(), metrics->end(),
                        [&metric](const auto& old) {
                            return old.metric == metric.metric;
                        })) {
            return false;
        }
        metrics->push_back(std::move(metric));
    }
    return true;
}

}  // namespace illuminator::plugin
