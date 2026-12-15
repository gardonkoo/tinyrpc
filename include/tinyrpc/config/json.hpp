#ifndef TINYRPC_CONFIG_JSON_HPP
#define TINYRPC_CONFIG_JSON_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/expected.hpp"

namespace tinyrpc::config {

class JsonParser;

// Restricted JSON value used by the HTTP admin interface. It covers the subset
// the admin API needs (null, bool, number, string, array, object) with a hard
// depth and size budget, and it is deliberately not a general purpose JSON
// library: no comments, no trailing commas, no NaN/Infinity.
//
// The bodies live in detail/config_json_impl.hpp; only the accessors that are a
// single return stay here, because a call is worth more than the include it would
// save.
class JsonValue {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;

    JsonValue() = default;

    Type type() const noexcept { return type_; }
    bool is_null() const noexcept { return type_ == Type::Null; }
    bool is_bool() const noexcept { return type_ == Type::Bool; }
    bool is_int() const noexcept { return type_ == Type::Int; }
    bool is_double() const noexcept { return type_ == Type::Double; }
    bool is_number() const noexcept { return is_int() || is_double(); }
    bool is_string() const noexcept { return type_ == Type::String; }
    bool is_array() const noexcept { return type_ == Type::Array; }
    bool is_object() const noexcept { return type_ == Type::Object; }

    Expected<bool> as_bool() const;

    Expected<std::int64_t> as_int() const;

    Expected<double> as_double() const;

    Expected<std::string_view> as_string() const;

    // Returns nullptr when the value is not an array or the index is out of
    // range, so callers can branch without unwrapping Expected twice.
    const JsonValue* at(std::size_t index) const;

    const JsonValue* find(std::string_view key) const;

    bool contains(std::string_view key) const { return find(key) != nullptr; }

    const Array* array_items() const noexcept { return is_array() ? &array_ : nullptr; }
    const Object* object_items() const noexcept { return is_object() ? &object_ : nullptr; }

    std::size_t size() const noexcept;

private:
    friend class JsonParser;

    void set_bool(bool value);

    void set_int(std::int64_t value);

    void set_double(double value);

    void set_string(std::string value);

    void set_array(Array value);

    void set_object(Object value);

    Type type_ = Type::Null;
    bool bool_ = false;
    std::int64_t int_ = 0;
    double double_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
};

// Single pass recursive descent parser. The whole document must be consumed;
// trailing bytes are a parse error.
class JsonParser {
public:
    static Expected<JsonValue> parse(std::string_view text);

private:
    explicit JsonParser(std::string_view text) : text_(text) {}

    std::size_t position() const noexcept { return position_; }

    bool at_end() const noexcept { return position_ >= text_.size(); }

    char peek() const noexcept { return at_end() ? '\0' : text_[position_]; }

    char take() noexcept { return at_end() ? '\0' : text_[position_++]; }

    void skip_whitespace() noexcept;

    bool consume(char expected) noexcept;

    Expected<JsonValue> parse_value(std::size_t depth);

    Expected<JsonValue> parse_literal(std::string_view literal, bool value);

    Expected<JsonValue> parse_null();

    Expected<JsonValue> parse_object(std::size_t depth);

    Expected<JsonValue> parse_array(std::size_t depth);

    Expected<std::string> parse_string();

    Expected<std::uint32_t> parse_unicode_escape();

    Expected<std::uint32_t> parse_hex4();

    static void append_utf8(std::string& output, std::uint32_t code_point);

    Expected<JsonValue> parse_number();

    std::string_view text_;
    std::size_t position_ = 0;
};

}  // namespace tinyrpc::config

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/config_json_impl.hpp"
#endif

#endif  // TINYRPC_CONFIG_JSON_HPP