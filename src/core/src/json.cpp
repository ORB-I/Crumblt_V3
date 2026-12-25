#include "crumblt/core/json.hpp"

#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <sstream>

namespace crumblt::json {

namespace {

const Value& null_value() {
    static const Value value;
    return value;
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class Parser {
public:
    Parser(const std::string& text) : text_(text) {}

    bool parse(Value& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        if (pos_ != text_.size()) {
            fail("unexpected trailing characters");
            return false;
        }
        return true;
    }

    const std::string& error() const { return error_; }

private:
    const std::string& text_;
    size_t pos_{0};
    std::string error_;

    void fail(const std::string& message) {
        if (error_.empty()) {
            std::ostringstream ss;
            ss << message << " at byte " << pos_;
            error_ = ss.str();
        }
    }

    void skip_ws() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool consume(char expected) {
        if (pos_ < text_.size() && text_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool consume_literal(const char* literal) {
        size_t i = 0;
        while (literal[i] != '\0') {
            if (pos_ + i >= text_.size() || text_[pos_ + i] != literal[i]) return false;
            ++i;
        }
        pos_ += i;
        return true;
    }

    bool parse_value(Value& out, int depth) {
        if (depth > 128) {
            fail("maximum nesting depth exceeded");
            return false;
        }
        skip_ws();
        if (pos_ >= text_.size()) {
            fail("unexpected end of input");
            return false;
        }
        const char c = text_[pos_];
        if (c == '{') return parse_object(out, depth + 1);
        if (c == '[') return parse_array(out, depth + 1);
        if (c == '"') {
            std::string value;
            if (!parse_string(value)) return false;
            out = Value::make_string(std::move(value));
            return true;
        }
        if (c == 't') {
            if (!consume_literal("true")) { fail("invalid literal"); return false; }
            out = Value::make_bool(true);
            return true;
        }
        if (c == 'f') {
            if (!consume_literal("false")) { fail("invalid literal"); return false; }
            out = Value::make_bool(false);
            return true;
        }
        if (c == 'n') {
            if (!consume_literal("null")) { fail("invalid literal"); return false; }
            out = Value();
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            double number = 0.0;
            if (!parse_number(number)) return false;
            out = Value::make_number(number);
            return true;
        }
        fail("unexpected character");
        return false;
    }

    bool parse_object(Value& out, int depth) {
        if (!consume('{')) {
            fail("expected '{'");
            return false;
        }
        Value object = Value::make_object();
        skip_ws();
        if (consume('}')) {
            out = std::move(object);
            return true;
        }
        while (true) {
            skip_ws();
            if (pos_ >= text_.size() || text_[pos_] != '"') {
                fail("expected object key string");
                return false;
            }
            std::string key;
            if (!parse_string(key)) return false;
            if (object.contains(key)) {
                fail("duplicate object key");
                return false;
            }
            skip_ws();
            if (!consume(':')) {
                fail("expected ':' after object key");
                return false;
            }
            Value value;
            if (!parse_value(value, depth)) return false;
            object.as_object().emplace(std::move(key), std::move(value));
            skip_ws();
            if (consume('}')) break;
            if (!consume(',')) {
                fail("expected ',' or '}' in object");
                return false;
            }
        }
        out = std::move(object);
        return true;
    }

    bool parse_array(Value& out, int depth) {
        if (!consume('[')) {
            fail("expected '['");
            return false;
        }
        Value array = Value::make_array();
        skip_ws();
        if (consume(']')) {
            out = std::move(array);
            return true;
        }
        while (true) {
            Value value;
            if (!parse_value(value, depth)) return false;
            array.as_array().push_back(std::move(value));
            skip_ws();
            if (consume(']')) break;
            if (!consume(',')) {
                fail("expected ',' or ']' in array");
                return false;
            }
        }
        out = std::move(array);
        return true;
    }

    static int hex_digit(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > text_.size()) {
            fail("truncated \\u escape");
            return false;
        }
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const int digit = hex_digit(text_[pos_ + i]);
            if (digit < 0) {
                fail("invalid \\u escape");
                return false;
            }
            value = (value << 4) | static_cast<uint32_t>(digit);
        }
        pos_ += 4;
        out = value;
        return true;
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) {
            fail("expected string");
            return false;
        }
        std::string result;
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') {
                out = std::move(result);
                return true;
            }
            if (c < 0x20) {
                fail("unescaped control character in string");
                return false;
            }
            if (c != '\\') {
                result.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= text_.size()) {
                fail("truncated escape sequence");
                return false;
            }
            const char esc = text_[pos_++];
            switch (esc) {
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case '/': result.push_back('/'); break;
                case 'b': result.push_back('\b'); break;
                case 'f': result.push_back('\f'); break;
                case 'n': result.push_back('\n'); break;
                case 'r': result.push_back('\r'); break;
                case 't': result.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                            fail("unpaired UTF-16 surrogate");
                            return false;
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!parse_hex4(low)) return false;
                        if (low < 0xDC00 || low > 0xDFFF) {
                            fail("invalid UTF-16 surrogate pair");
                            return false;
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail("unpaired UTF-16 surrogate");
                        return false;
                    }
                    append_utf8(result, cp);
                    break;
                }
                default:
                    fail("invalid escape sequence");
                    return false;
            }
        }
        fail("unterminated string");
        return false;
    }

    bool parse_number(double& out) {
        const size_t start = pos_;
        if (pos_ < text_.size() && text_[pos_] == '-') ++pos_;
        if (pos_ >= text_.size()) {
            fail("truncated number");
            return false;
        }
        if (text_[pos_] == '0') {
            ++pos_;
            if (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                fail("leading zero in number");
                return false;
            }
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        } else {
            fail("invalid number");
            return false;
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                fail("invalid fraction in number");
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) ++pos_;
            if (pos_ >= text_.size() || text_[pos_] < '0' || text_[pos_] > '9') {
                fail("invalid exponent in number");
                return false;
            }
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9') ++pos_;
        }
        const std::string token = text_.substr(start, pos_ - start);
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(value)) {
            fail("number is not finite");
            return false;
        }
        out = value;
        return true;
    }
};

std::string format_number(double value) {
    if (!std::isfinite(value)) return "0";
    if (value == 0.0) return "0";
    const double rounded = std::round(value);
    if (std::fabs(value - rounded) < 1e-9 && std::fabs(value) < 9007199254740992.0) {
        std::ostringstream ss;
        ss << std::fixed << std::setprecision(0) << rounded;
        return ss.str();
    }
    std::ostringstream ss;
    ss << std::setprecision(17) << value;
    return ss.str();
}

} // namespace

Value::Value(bool value) : type_(Type::Bool), bool_value_(value) {}
Value::Value(double value) : type_(Type::Number), number_value_(value) {}
Value::Value(std::string value) : type_(Type::String), string_value_(std::move(value)) {}

Value Value::make_array() {
    Value value;
    value.type_ = Type::Array;
    return value;
}

Value Value::make_object() {
    Value value;
    value.type_ = Type::Object;
    return value;
}

Value Value::make_bool(bool value) {
    return Value(value);
}

Value Value::make_number(double value) {
    return Value(value);
}

Value Value::make_integer(int64_t value) {
    return Value(static_cast<double>(value));
}

Value Value::make_unsigned(uint64_t value) {
    return Value(static_cast<double>(value));
}

Value Value::make_string(std::string value) {
    return Value(std::move(value));
}

bool Value::as_bool(bool fallback) const {
    return type_ == Type::Bool ? bool_value_ : fallback;
}

double Value::as_number(double fallback) const {
    return type_ == Type::Number ? number_value_ : fallback;
}

int64_t Value::as_int64(int64_t fallback) const {
    if (type_ != Type::Number || !std::isfinite(number_value_)) return fallback;
    return static_cast<int64_t>(number_value_);
}

uint64_t Value::as_uint64(uint64_t fallback) const {
    if (type_ != Type::Number || !std::isfinite(number_value_) || number_value_ < 0.0) {
        return fallback;
    }
    return static_cast<uint64_t>(number_value_);
}

const std::string& Value::as_string() const {
    static const std::string empty;
    return type_ == Type::String ? string_value_ : empty;
}

const std::vector<Value>& Value::as_array() const {
    static const std::vector<Value> empty;
    return type_ == Type::Array ? array_value_ : empty;
}

std::vector<Value>& Value::as_array() {
    if (type_ != Type::Array) {
        type_ = Type::Array;
        array_value_.clear();
    }
    return array_value_;
}

const std::map<std::string, Value>& Value::as_object() const {
    static const std::map<std::string, Value> empty;
    return type_ == Type::Object ? object_value_ : empty;
}

std::map<std::string, Value>& Value::as_object() {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_value_.clear();
    }
    return object_value_;
}

const Value* Value::find(const std::string& key) const {
    if (type_ != Type::Object) return nullptr;
    auto it = object_value_.find(key);
    return it == object_value_.end() ? nullptr : &it->second;
}

Value* Value::find(const std::string& key) {
    if (type_ != Type::Object) return nullptr;
    auto it = object_value_.find(key);
    return it == object_value_.end() ? nullptr : &it->second;
}

bool Value::contains(const std::string& key) const {
    return find(key) != nullptr;
}

Value& Value::operator[](const std::string& key) {
    return as_object()[key];
}

const Value& Value::operator[](const std::string& key) const {
    const Value* value = find(key);
    return value ? *value : null_value();
}

void Value::push_back(Value value) {
    as_array().push_back(std::move(value));
}

size_t Value::size() const {
    if (type_ == Type::Array) return array_value_.size();
    if (type_ == Type::Object) return object_value_.size();
    return 0;
}

std::string Value::dump(int indent) const {
    std::string pad;
    std::string child_pad;
    std::string out;
    if (indent > 0) {
        pad.assign(static_cast<size_t>(indent), ' ');
        child_pad.assign(static_cast<size_t>(indent + 2), ' ');
    }
    switch (type_) {
        case Type::Null:
            return "null";
        case Type::Bool:
            return bool_value_ ? "true" : "false";
        case Type::Number:
            return format_number(number_value_);
        case Type::String:
            return "\"" + escape_string(string_value_) + "\"";
        case Type::Array: {
            if (array_value_.empty()) return "[]";
            out += "[";
            for (size_t i = 0; i < array_value_.size(); ++i) {
                if (indent > 0) out += "\n" + child_pad;
                out += array_value_[i].dump(indent > 0 ? indent + 2 : 0);
                if (i + 1 < array_value_.size()) out += ",";
            }
            if (indent > 0) out += "\n" + pad;
            out += "]";
            return out;
        }
        case Type::Object: {
            if (object_value_.empty()) return "{}";
            out += "{";
            size_t i = 0;
            for (const auto& [key, value] : object_value_) {
                if (indent > 0) out += "\n" + child_pad;
                out += "\"" + escape_string(key) + "\":";
                if (indent > 0) out += " ";
                out += value.dump(indent > 0 ? indent + 2 : 0);
                if (++i < object_value_.size()) out += ",";
            }
            if (indent > 0) out += "\n" + pad;
            out += "}";
            return out;
        }
    }
    return "null";
}

bool Value::parse(const std::string& text, Value& out, std::string& error) {
    Parser parser(text);
    Value value;
    if (!parser.parse(value)) {
        error = parser.error();
        return false;
    }
    out = std::move(value);
    return true;
}

std::string escape_string(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(hex[(c >> 4) & 0xF]);
                    out.push_back(hex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

} // namespace crumblt::json
