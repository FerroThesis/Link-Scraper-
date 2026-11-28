#include "link_scraper/json.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace link_scraper {

namespace {

const std::string& empty_string() {
    static const std::string kEmpty;
    return kEmpty;
}

const JsonArray& empty_array() {
    static const JsonArray kEmpty;
    return kEmpty;
}

const JsonObject& empty_object() {
    static const JsonObject kEmpty;
    return kEmpty;
}

const JsonValue& null_value() {
    static const JsonValue kNull;
    return kNull;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.append("\xEF\xBF\xBD");
    }
}

class Parser {
public:
    explicit Parser(std::string_view input) : s_(input), pos_(0) {}

    JsonValue parse_root() {
        skip_ws();
        JsonValue v = parse_value(0);
        skip_ws();
        if (pos_ != s_.size()) {
            throw JsonParseError("Unexpected trailing characters in JSON");
        }
        return v;
    }

private:
    static constexpr int kMaxDepth = 512;

    std::string_view s_;
    std::size_t pos_;

    void skip_ws() {
        while (pos_ < s_.size()) {
            unsigned char c = static_cast<unsigned char>(s_[pos_]);
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    char peek() const {
        if (pos_ >= s_.size()) {
            throw JsonParseError("Unexpected end of JSON input");
        }
        return s_[pos_];
    }

    char get_char() {
        char c = peek();
        ++pos_;
        return c;
    }

    bool match(std::string_view lit) {
        if (s_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    std::uint32_t parse_hex4() {
        if (pos_ + 4 > s_.size()) {
            throw JsonParseError("Incomplete \\u escape in JSON string");
        }
        std::uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') {
                val |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                val |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                val |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                throw JsonParseError("Invalid hex digit in \\u escape");
            }
        }
        return val;
    }

    std::string parse_string() {
        if (get_char() != '"') {
            throw JsonParseError("Expected '\"'");
        }
        std::string out;
        while (pos_ < s_.size()) {
            char c = get_char();
            if (c == '"') {
                return out;
            }
            if (c == '\\') {
                char esc = get_char();
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t cp = parse_hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                std::uint32_t low = parse_hex4();
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                                }
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        throw JsonParseError("Invalid escape character in JSON string");
                }
            } else {
                out.push_back(c);
            }
        }
        throw JsonParseError("Unterminated JSON string");
    }

    JsonValue parse_number() {
        std::size_t start = pos_;
        if (s_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            throw JsonParseError("Invalid JSON number");
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else {
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
            }
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                throw JsonParseError("Invalid fractional part in JSON number");
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                throw JsonParseError("Invalid exponent in JSON number");
            }
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
            }
        }
        std::string token(s_.substr(start, pos_ - start));
        char* end_ptr = nullptr;
        double val = std::strtod(token.c_str(), &end_ptr);
        if (end_ptr != token.c_str() + token.size()) {
            throw JsonParseError("Failed to convert JSON number");
        }
        return JsonValue(val);
    }

    JsonValue parse_array(int depth) {
        get_char();  // '['
        JsonArray arr;
        skip_ws();
        if (peek() == ']') {
            get_char();
            return JsonValue(std::move(arr));
        }
        while (true) {
            skip_ws();
            arr.push_back(parse_value(depth + 1));
            skip_ws();
            char c = get_char();
            if (c == ']') {
                break;
            }
            if (c != ',') {
                throw JsonParseError("Expected ',' or ']' in JSON array");
            }
        }
        return JsonValue(std::move(arr));
    }

    JsonValue parse_object(int depth) {
        get_char();  // '{'
        JsonObject obj;
        skip_ws();
        if (peek() == '}') {
            get_char();
            return JsonValue(std::move(obj));
        }
        while (true) {
            skip_ws();
            std::string key = parse_string();
            skip_ws();
            if (get_char() != ':') {
                throw JsonParseError("Expected ':' after object key");
            }
            skip_ws();
            obj.insert_or_assign(std::move(key), parse_value(depth + 1));
            skip_ws();
            char c = get_char();
            if (c == '}') {
                break;
            }
            if (c != ',') {
                throw JsonParseError("Expected ',' or '}' in JSON object");
            }
        }
        return JsonValue(std::move(obj));
    }

    JsonValue parse_value(int depth) {
        if (depth > kMaxDepth) {
            throw JsonParseError("JSON nesting depth exceeded");
        }
        skip_ws();
        char c = peek();
        if (c == '"') return JsonValue(parse_string());
        if (c == '{') return parse_object(depth);
        if (c == '[') return parse_array(depth);
        if (c == 't' && match("true")) return JsonValue(true);
        if (c == 'f' && match("false")) return JsonValue(false);
        if (c == 'n' && match("null")) return JsonValue(nullptr);
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) return parse_number();
        throw JsonParseError("Unexpected character in JSON");
    }
};

void dump_escaped_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out.append(buf);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

}  // namespace

bool JsonValue::as_bool(bool fallback) const {
    if (auto* p = std::get_if<bool>(&data_)) return *p;
    return fallback;
}

double JsonValue::as_double(double fallback) const {
    if (auto* p = std::get_if<double>(&data_)) return *p;
    return fallback;
}

std::int64_t JsonValue::as_int(std::int64_t fallback) const {
    if (auto* p = std::get_if<double>(&data_)) return static_cast<std::int64_t>(*p);
    return fallback;
}

const std::string& JsonValue::as_string() const {
    if (auto* p = std::get_if<std::string>(&data_)) return *p;
    return empty_string();
}

std::string JsonValue::as_string_or(std::string_view fallback) const {
    if (auto* p = std::get_if<std::string>(&data_)) return *p;
    return std::string(fallback);
}

const JsonArray& JsonValue::as_array() const {
    if (auto* p = std::get_if<JsonArray>(&data_)) return *p;
    return empty_array();
}

const JsonObject& JsonValue::as_object() const {
    if (auto* p = std::get_if<JsonObject>(&data_)) return *p;
    return empty_object();
}

bool JsonValue::contains(std::string_view key) const {
    if (auto* p = std::get_if<JsonObject>(&data_)) {
        return p->find(key) != p->end();
    }
    return false;
}

const JsonValue& JsonValue::get(std::string_view key) const {
    if (auto* p = std::get_if<JsonObject>(&data_)) {
        auto it = p->find(key);
        if (it != p->end()) {
            return it->second;
        }
    }
    return null_value();
}

JsonValue JsonValue::parse(std::string_view input) {
    Parser parser(input);
    return parser.parse_root();
}

void JsonValue::dump_impl(std::string& out, int indent, int depth) const {
    if (is_null()) {
        out.append("null");
    } else if (is_bool()) {
        out.append(as_bool() ? "true" : "false");
    } else if (is_number()) {
        double v = as_double();
        double int_part = 0.0;
        if (std::modf(v, &int_part) == 0.0 && v >= -9e15 && v <= 9e15) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.0f", v);
            out.append(buf);
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", v);
            out.append(buf);
        }
    } else if (is_string()) {
        dump_escaped_string(out, as_string());
    } else if (is_array()) {
        const auto& arr = as_array();
        if (arr.empty()) {
            out.append("[]");
            return;
        }
        out.push_back('[');
        for (std::size_t i = 0; i < arr.size(); ++i) {
            if (i > 0) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            }
            arr[i].dump_impl(out, indent, depth + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        }
        out.push_back(']');
    } else if (is_object()) {
        const auto& obj = as_object();
        if (obj.empty()) {
            out.append("{}");
            return;
        }
        out.push_back('{');
        std::size_t idx = 0;
        for (const auto& [k, v] : obj) {
            if (idx++ > 0) out.push_back(',');
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
            }
            dump_escaped_string(out, k);
            out.push_back(':');
            if (indent >= 0) out.push_back(' ');
            v.dump_impl(out, indent, depth + 1);
        }
        if (indent >= 0) {
            out.push_back('\n');
            out.append(static_cast<std::size_t>(depth * indent), ' ');
        }
        out.push_back('}');
    }
}

std::string JsonValue::dump(int indent) const {
    std::string out;
    dump_impl(out, indent, 0);
    return out;
}

}  // namespace link_scraper
