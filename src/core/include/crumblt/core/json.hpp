#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace crumblt::json {

// Minimal, strict JSON value/parser shared by the supervisor HTTP API, the
// room upload validator, and the client join menu. It intentionally supports
// the full JSON grammar (objects, arrays, strings with escapes, numbers,
// booleans, null) so malformed uploads are rejected instead of being treated
// as empty documents by the older ad-hoc parsers.
class Value {
public:
    enum class Type {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Value() = default;
    explicit Value(bool value);
    explicit Value(double value);
    explicit Value(std::string value);

    static Value make_array();
    static Value make_object();
    static Value make_bool(bool value);
    static Value make_number(double value);
    static Value make_integer(int64_t value);
    static Value make_unsigned(uint64_t value);
    static Value make_string(std::string value);

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool fallback = false) const;
    double as_number(double fallback = 0.0) const;
    int64_t as_int64(int64_t fallback = 0) const;
    uint64_t as_uint64(uint64_t fallback = 0) const;
    const std::string& as_string() const;

    const std::vector<Value>& as_array() const;
    std::vector<Value>& as_array();
    const std::map<std::string, Value>& as_object() const;
    std::map<std::string, Value>& as_object();

    // Object helpers. find() returns nullptr when the key is absent.
    const Value* find(const std::string& key) const;
    Value* find(const std::string& key);
    bool contains(const std::string& key) const;
    Value& operator[](const std::string& key);
    const Value& operator[](const std::string& key) const;

    // Array helpers.
    void push_back(Value value);
    size_t size() const;

    std::string dump(int indent = 0) const;

    // Parses one complete JSON document. On failure, error contains a
    // human-readable message including the byte offset.
    static bool parse(const std::string& text, Value& out, std::string& error);

private:
    Type type_{Type::Null};
    bool bool_value_{false};
    double number_value_{0.0};
    std::string string_value_;
    std::vector<Value> array_value_;
    std::map<std::string, Value> object_value_;
};

std::string escape_string(const std::string& input);

} // namespace crumblt::json
