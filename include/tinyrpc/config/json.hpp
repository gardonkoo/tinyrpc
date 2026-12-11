#ifndef TINYRPC_CONFIG_JSON_HPP
#define TINYRPC_CONFIG_JSON_HPP

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::config {

class JsonParser;

// Restricted JSON value used by the HTTP admin interface. It covers the subset
// the admin API needs (null, bool, number, string, array, object) with a hard
// depth and size budget, and it is deliberately not a general purpose JSON
// library: no comments, no trailing commas, no NaN/Infinity.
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

    Expected<bool> as_bool() const {
        if (!is_bool()) {
            return ErrorCode::CONFIG_TYPE_MISMATCH;
        }
        return bool_;
    }

    Expected<std::int64_t> as_int() const {
        if (is_int()) {
            return int_;
        }
        if (is_double()) {
            // -2^63 is exact in a double and 2^63 is the first value past the
            // positive range, so the range is decided before the cast: converting
            // a double that does not fit to an integer is undefined behaviour,
            // which UBSan reports on 1e26.
            constexpr double kInt64Min =
                static_cast<double>(std::numeric_limits<std::int64_t>::min());
            constexpr double kInt64MaxExclusive = 9223372036854775808.0;
            if (!std::isfinite(double_) || double_ < kInt64Min || double_ >= kInt64MaxExclusive) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            const auto value = static_cast<std::int64_t>(double_);
            if (static_cast<double>(value) != double_) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return value;
        }
        return ErrorCode::CONFIG_TYPE_MISMATCH;
    }

    Expected<double> as_double() const {
        if (is_double()) {
            return double_;
        }
        if (is_int()) {
            return static_cast<double>(int_);
        }
        return ErrorCode::CONFIG_TYPE_MISMATCH;
    }

    Expected<std::string_view> as_string() const {
        if (!is_string()) {
            return ErrorCode::CONFIG_TYPE_MISMATCH;
        }
        return std::string_view(string_);
    }

    // Returns nullptr when the value is not an array or the index is out of
    // range, so callers can branch without unwrapping Expected twice.
    const JsonValue* at(std::size_t index) const {
        if (!is_array() || index >= array_.size()) {
            return nullptr;
        }
        return &array_[index];
    }

    const JsonValue* find(std::string_view key) const {
        if (!is_object()) {
            return nullptr;
        }
        const auto iterator = object_.find(std::string(key));
        return iterator == object_.end() ? nullptr : &iterator->second;
    }

    bool contains(std::string_view key) const { return find(key) != nullptr; }

    const Array* array_items() const noexcept { return is_array() ? &array_ : nullptr; }
    const Object* object_items() const noexcept { return is_object() ? &object_ : nullptr; }

    std::size_t size() const noexcept {
        switch (type_) {
            case Type::Array:
                return array_.size();
            case Type::Object:
                return object_.size();
            case Type::String:
                return string_.size();
            default:
                return 0;
        }
    }

private:
    friend class JsonParser;

    void set_bool(bool value) {
        type_ = Type::Bool;
        bool_ = value;
    }

    void set_int(std::int64_t value) {
        type_ = Type::Int;
        int_ = value;
    }

    void set_double(double value) {
        type_ = Type::Double;
        double_ = value;
    }

    void set_string(std::string value) {
        type_ = Type::String;
        string_ = std::move(value);
    }

    void set_array(Array value) {
        type_ = Type::Array;
        array_ = std::move(value);
    }

    void set_object(Object value) {
        type_ = Type::Object;
        object_ = std::move(value);
    }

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
    static Expected<JsonValue> parse(std::string_view text) {
        if (text.size() > JSON_MAX_DOCUMENT_SIZE) {
            TINYRPC_LOG_ERROR("json document exceeds %zu bytes", JSON_MAX_DOCUMENT_SIZE);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        JsonParser parser(text);
        auto value = parser.parse_value(0);
        if (!value.has_value()) {
            return value.error();
        }
        parser.skip_whitespace();
        if (parser.position() != text.size()) {
            TINYRPC_LOG_ERROR("json document has %zu trailing bytes",
                              text.size() - parser.position());
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        return value;
    }

private:
    explicit JsonParser(std::string_view text) : text_(text) {}

    std::size_t position() const noexcept { return position_; }

    bool at_end() const noexcept { return position_ >= text_.size(); }

    char peek() const noexcept { return at_end() ? '\0' : text_[position_]; }

    char take() noexcept { return at_end() ? '\0' : text_[position_++]; }

    void skip_whitespace() noexcept {
        while (!at_end()) {
            const char character = text_[position_];
            if (character != ' ' && character != '\t' && character != '\n' && character != '\r') {
                break;
            }
            ++position_;
        }
    }

    bool consume(char expected) noexcept {
        skip_whitespace();
        if (peek() != expected) {
            return false;
        }
        ++position_;
        return true;
    }

    Expected<JsonValue> parse_value(std::size_t depth) {
        if (depth > JSON_MAX_RECURSION_DEPTH) {
            TINYRPC_LOG_ERROR("json nesting exceeds %zu levels", JSON_MAX_RECURSION_DEPTH);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        skip_whitespace();
        if (at_end()) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        switch (peek()) {
            case '{':
                return parse_object(depth);
            case '[':
                return parse_array(depth);
            case '"': {
                auto text = parse_string();
                if (!text.has_value()) {
                    return text.error();
                }
                JsonValue value;
                value.set_string(std::move(text.value()));
                return value;
            }
            case 't':
                return parse_literal("true", true);
            case 'f':
                return parse_literal("false", false);
            case 'n':
                return parse_null();
            default:
                return parse_number();
        }
    }

    Expected<JsonValue> parse_literal(std::string_view literal, bool value) {
        if (text_.substr(position_, literal.size()) != literal) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        position_ += literal.size();
        JsonValue result;
        result.set_bool(value);
        return result;
    }

    Expected<JsonValue> parse_null() {
        if (text_.substr(position_, 4) != "null") {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        position_ += 4;
        return JsonValue{};
    }

    Expected<JsonValue> parse_object(std::size_t depth) {
        ++position_;  // '{'
        JsonValue::Object members;
        if (consume('}')) {
            JsonValue result;
            result.set_object(std::move(members));
            return result;
        }
        for (;;) {
            skip_whitespace();
            if (peek() != '"') {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            auto key = parse_string();
            if (!key.has_value()) {
                return key.error();
            }
            if (!consume(':')) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            auto value = parse_value(depth + 1);
            if (!value.has_value()) {
                return value.error();
            }
            if (members.size() >= JSON_MAX_OBJECT_MEMBERS &&
                members.find(key.value()) == members.end()) {
                TINYRPC_LOG_ERROR("json object exceeds %zu members", JSON_MAX_OBJECT_MEMBERS);
                return ErrorCode::LIMIT_EXCEEDED;
            }
            const bool replaced = members.find(key.value()) != members.end();
            if (replaced) {
                TINYRPC_LOG_WARN("json object key overridden by a later value");
            }
            members.insert_or_assign(std::move(key.value()), std::move(value.value()));
            if (consume('}')) {
                break;
            }
            if (!consume(',')) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
        }
        JsonValue result;
        result.set_object(std::move(members));
        return result;
    }

    Expected<JsonValue> parse_array(std::size_t depth) {
        ++position_;  // '['
        JsonValue::Array elements;
        if (consume(']')) {
            JsonValue result;
            result.set_array(std::move(elements));
            return result;
        }
        for (;;) {
            if (elements.size() >= JSON_MAX_ARRAY_ELEMENTS) {
                TINYRPC_LOG_ERROR("json array exceeds %zu elements", JSON_MAX_ARRAY_ELEMENTS);
                return ErrorCode::LIMIT_EXCEEDED;
            }
            auto value = parse_value(depth + 1);
            if (!value.has_value()) {
                return value.error();
            }
            elements.push_back(std::move(value.value()));
            if (consume(']')) {
                break;
            }
            if (!consume(',')) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
        }
        JsonValue result;
        result.set_array(std::move(elements));
        return result;
    }

    Expected<std::string> parse_string() {
        ++position_;  // '"'
        std::string result;
        for (;;) {
            if (at_end()) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            const char character = take();
            if (character == '"') {
                return result;
            }
            if (static_cast<unsigned char>(character) < 0x20U) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            if (character != '\\') {
                result.push_back(character);
            } else {
                if (at_end()) {
                    return ErrorCode::CONFIG_PARSE_ERROR;
                }
                const char escape = take();
                switch (escape) {
                    case '"':
                        result.push_back('"');
                        break;
                    case '\\':
                        result.push_back('\\');
                        break;
                    case '/':
                        result.push_back('/');
                        break;
                    case 'b':
                        result.push_back('\b');
                        break;
                    case 'f':
                        result.push_back('\f');
                        break;
                    case 'n':
                        result.push_back('\n');
                        break;
                    case 'r':
                        result.push_back('\r');
                        break;
                    case 't':
                        result.push_back('\t');
                        break;
                    case 'u': {
                        const auto code_point = parse_unicode_escape();
                        if (!code_point.has_value()) {
                            return code_point.error();
                        }
                        append_utf8(result, code_point.value());
                        break;
                    }
                    default:
                        return ErrorCode::CONFIG_PARSE_ERROR;
                }
            }
            if (result.size() > JSON_MAX_STRING_LENGTH) {
                TINYRPC_LOG_ERROR("json string exceeds %zu bytes", JSON_MAX_STRING_LENGTH);
                return ErrorCode::LIMIT_EXCEEDED;
            }
        }
    }

    Expected<std::uint32_t> parse_unicode_escape() {
        auto code_unit = parse_hex4();
        if (!code_unit.has_value()) {
            return code_unit.error();
        }
        std::uint32_t value = code_unit.value();
        if (value >= 0xD800U && value <= 0xDBFFU) {
            // A high surrogate must be followed by an escaped low surrogate.
            if (text_.substr(position_, 2) != "\\u") {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            position_ += 2;
            auto low = parse_hex4();
            if (!low.has_value()) {
                return low.error();
            }
            if (low.value() < 0xDC00U || low.value() > 0xDFFFU) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            value = 0x10000U + ((value - 0xD800U) << 10U) + (low.value() - 0xDC00U);
            return value;
        }
        if (value >= 0xDC00U && value <= 0xDFFFU) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        return value;
    }

    Expected<std::uint32_t> parse_hex4() {
        if (text_.size() - position_ < 4) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        std::uint32_t value = 0;
        for (int index = 0; index < 4; ++index) {
            const char character = text_[position_++];
            std::uint32_t digit = 0;
            if (character >= '0' && character <= '9') {
                digit = static_cast<std::uint32_t>(character - '0');
            } else if (character >= 'a' && character <= 'f') {
                digit = static_cast<std::uint32_t>(character - 'a' + 10);
            } else if (character >= 'A' && character <= 'F') {
                digit = static_cast<std::uint32_t>(character - 'A' + 10);
            } else {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            value = (value << 4U) | digit;
        }
        return value;
    }

    static void append_utf8(std::string& output, std::uint32_t code_point) {
        if (code_point <= 0x7FU) {
            output.push_back(static_cast<char>(code_point));
        } else if (code_point <= 0x7FFU) {
            output.push_back(static_cast<char>(0xC0U | (code_point >> 6U)));
            output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else if (code_point <= 0xFFFFU) {
            output.push_back(static_cast<char>(0xE0U | (code_point >> 12U)));
            output.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
            output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        } else {
            output.push_back(static_cast<char>(0xF0U | (code_point >> 18U)));
            output.push_back(static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU)));
            output.push_back(static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU)));
            output.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        }
    }

    Expected<JsonValue> parse_number() {
        const std::size_t begin = position_;
        if (peek() == '-') {
            ++position_;
        }
        if (at_end()) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        if (peek() == '0') {
            ++position_;
        } else if (peek() >= '1' && peek() <= '9') {
            while (!at_end() && peek() >= '0' && peek() <= '9') {
                ++position_;
            }
        } else {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        bool is_double = false;
        if (peek() == '.') {
            is_double = true;
            ++position_;
            const std::size_t fraction_begin = position_;
            while (!at_end() && peek() >= '0' && peek() <= '9') {
                ++position_;
            }
            if (position_ == fraction_begin) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            is_double = true;
            ++position_;
            if (peek() == '+' || peek() == '-') {
                ++position_;
            }
            const std::size_t exponent_begin = position_;
            while (!at_end() && peek() >= '0' && peek() <= '9') {
                ++position_;
            }
            if (position_ == exponent_begin) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
        }

        const char* first = text_.data() + begin;
        const char* last = text_.data() + position_;
        JsonValue result;
        if (is_double) {
            double value = 0.0;
            const auto parsed = std::from_chars(first, last, value);
            if (parsed.ec != std::errc() || parsed.ptr != last) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            result.set_double(value);
            return result;
        }
        std::int64_t value = 0;
        const auto parsed = std::from_chars(first, last, value);
        if (parsed.ec == std::errc::result_out_of_range) {
            // Integer syntax beyond int64 is still a valid JSON number; keep it
            // as a double so as_int() can report the range error at access time.
            double wide = 0.0;
            const auto widened = std::from_chars(first, last, wide);
            if (widened.ec != std::errc() || widened.ptr != last) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            result.set_double(wide);
            return result;
        }
        if (parsed.ec != std::errc() || parsed.ptr != last) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        result.set_int(value);
        return result;
    }

    std::string_view text_;
    std::size_t position_ = 0;
};

}  // namespace tinyrpc::config

#endif  // TINYRPC_CONFIG_JSON_HPP
