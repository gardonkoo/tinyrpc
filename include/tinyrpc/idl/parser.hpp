#ifndef TINYRPC_IDL_PARSER_HPP
#define TINYRPC_IDL_PARSER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace tinyrpc::idl {

namespace detail {

enum class TokenType : std::uint8_t {
    END,
    IDENTIFIER,
    INTEGER,
    LBRACE,
    RBRACE,
    LPAREN,
    RPAREN,
    LBRACKET,
    RBRACKET,
    LANGLE,
    RANGLE,
    EQUALS,
    SEMICOLON,
    COMMA,
    DOT,
    MINUS,
};

struct Token {
    TokenType type = TokenType::END;
    std::string_view text;
    std::int64_t integer = 0;
    std::size_t line = 1;
};

inline bool is_identifier_start(char character) noexcept {
    return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
           character == '_';
}

inline bool is_identifier_character(char character) noexcept {
    return is_identifier_start(character) || (character >= '0' && character <= '9');
}

inline bool is_digit(char character) noexcept {
    return character >= '0' && character <= '9';
}

// Hand written IDL lexer: identifiers, decimal integers, punctuation, and
// `//` / `/* */` comments. No string literals are needed by the grammar.
class Lexer {
public:
    explicit Lexer(std::string_view source) noexcept : source_(source) {}

    Expected<Token> next() {
        while (offset_ < source_.size()) {
            const char current = source_[offset_];
            if (current == ' ' || current == '\t' || current == '\r') {
                ++offset_;
                continue;
            }
            if (current == '\n') {
                ++offset_;
                ++line_;
                continue;
            }
            if (current == '/' && offset_ + 1 < source_.size()) {
                const char following = source_[offset_ + 1];
                if (following == '/') {
                    offset_ += 2;
                    while (offset_ < source_.size() && source_[offset_] != '\n') {
                        ++offset_;
                    }
                    continue;
                }
                if (following == '*') {
                    offset_ += 2;
                    bool closed = false;
                    while (offset_ < source_.size()) {
                        if (source_[offset_] == '*' && offset_ + 1 < source_.size() &&
                            source_[offset_ + 1] == '/') {
                            offset_ += 2;
                            closed = true;
                            break;
                        }
                        if (source_[offset_] == '\n') {
                            ++line_;
                        }
                        ++offset_;
                    }
                    if (!closed) {
                        return ErrorCode::IDL_SYNTAX_ERROR;
                    }
                    continue;
                }
            }
            break;
        }

        Token token;
        token.line = line_;
        if (offset_ >= source_.size()) {
            token.type = TokenType::END;
            return token;
        }

        const char current = source_[offset_];
        switch (current) {
            case '{':
                ++offset_;
                token.type = TokenType::LBRACE;
                return token;
            case '}':
                ++offset_;
                token.type = TokenType::RBRACE;
                return token;
            case '(':
                ++offset_;
                token.type = TokenType::LPAREN;
                return token;
            case ')':
                ++offset_;
                token.type = TokenType::RPAREN;
                return token;
            case '[':
                ++offset_;
                token.type = TokenType::LBRACKET;
                return token;
            case ']':
                ++offset_;
                token.type = TokenType::RBRACKET;
                return token;
            case '<':
                ++offset_;
                token.type = TokenType::LANGLE;
                return token;
            case '>':
                ++offset_;
                token.type = TokenType::RANGLE;
                return token;
            case '=':
                ++offset_;
                token.type = TokenType::EQUALS;
                return token;
            case ';':
                ++offset_;
                token.type = TokenType::SEMICOLON;
                return token;
            case ',':
                ++offset_;
                token.type = TokenType::COMMA;
                return token;
            case '.':
                ++offset_;
                token.type = TokenType::DOT;
                return token;
            case '-':
                ++offset_;
                token.type = TokenType::MINUS;
                return token;
            default:
                break;
        }

        if (is_identifier_start(current)) {
            const std::size_t start = offset_;
            while (offset_ < source_.size() && is_identifier_character(source_[offset_])) {
                ++offset_;
            }
            const std::size_t length = offset_ - start;
            if (length > IDL_MAX_IDENTIFIER_LENGTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            token.type = TokenType::IDENTIFIER;
            token.text = source_.substr(start, length);
            return token;
        }

        if (is_digit(current)) {
            std::int64_t value = 0;
            while (offset_ < source_.size() && is_digit(source_[offset_])) {
                const int digit = source_[offset_] - '0';
                if (value > (INT64_MAX - digit) / 10) {
                    return ErrorCode::VALUE_OVERFLOW;
                }
                value = value * 10 + digit;
                ++offset_;
            }
            token.type = TokenType::INTEGER;
            token.integer = value;
            return token;
        }

        return ErrorCode::IDL_SYNTAX_ERROR;
    }

private:
    std::string_view source_;
    std::size_t offset_ = 0;
    std::size_t line_ = 1;
};

inline bool builtin_field_type(std::string_view name, FieldType& type) noexcept {
    struct Entry {
        std::string_view name;
        FieldType type;
    };
    static const Entry entries[] = {
        {"bool", FieldType::BOOL},         {"int32", FieldType::INT32},
        {"int64", FieldType::INT64},       {"uint32", FieldType::UINT32},
        {"uint64", FieldType::UINT64},     {"sint32", FieldType::SINT32},
        {"sint64", FieldType::SINT64},     {"fixed32", FieldType::FIXED32},
        {"fixed64", FieldType::FIXED64},   {"sfixed32", FieldType::SFIXED32},
        {"sfixed64", FieldType::SFIXED64}, {"float", FieldType::FLOAT},
        {"double", FieldType::DOUBLE},     {"string", FieldType::STRING},
        {"bytes", FieldType::BYTES},
    };
    for (const Entry& entry : entries) {
        if (entry.name == name) {
            type = entry.type;
            return true;
        }
    }
    return false;
}

}  // namespace detail

// Recursive descent IDL parser.
//
// Grammar:
//   schema  := (package | message | enum | service)*
//   package := "package" dotted_name ";"
//   message := "message" identifier "{" field* "}"
//   field   := label type identifier "=" integer ("[" options "]")? ";"
//   label   := "optional" | "required" | "repeated"
//   enum    := "enum" identifier "{" (identifier "=" ("-")? integer ";")* "}"
//   service := "service" identifier "{" ("rpc" identifier
//                                        "(" "stream"? type ")" "returns"
//                                        "(" "stream"? type ")" ";")* "}"
// `stream` marks the side that may send more than one message, which is the whole
// difference between the four kinds of method; the payload types are ordinary messages
// either way, so nothing below the signature has to know a method streams.
class Parser {
public:
    Parser(std::string_view source, Schema& schema) : lexer_(source), schema_(schema) {}

    Expected<void> parse() {
        const Expected<detail::Token> first = lexer_.next();
        if (!first) {
            return first.error();
        }
        current_ = first.value();

        while (!at(detail::TokenType::END)) {
            if (at_keyword("package")) {
                const Expected<void> parsed = parse_package();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("message")) {
                const Expected<void> parsed = parse_message();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("enum")) {
                const Expected<void> parsed = parse_enum();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("service")) {
                const Expected<void> parsed = parse_service();
                if (!parsed) {
                    return parsed.error();
                }
            } else {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
        }
        return build_schema();
    }

private:
    struct FieldSpec {
        std::string name;
        std::string type;
        FieldLabel label = FieldLabel::OPTIONAL;
        std::uint32_t number = 0;
        bool packed = false;
        bool is_map = false;
        std::string key_type;
        std::string value_type;
        std::string oneof_name;
    };

    struct OneofSpec {
        std::string name;
        std::vector<std::uint32_t> members;
    };

    struct MessageSpec {
        std::string name;
        std::vector<FieldSpec> fields;
        std::vector<OneofSpec> oneofs;
    };

    struct EnumValueSpec {
        std::string name;
        std::int32_t number = 0;
    };

    struct EnumSpec {
        std::string name;
        std::vector<EnumValueSpec> values;
    };

    struct MethodSpec {
        std::string name;
        std::string request;
        std::string response;
        // `stream` on either side of the signature. Not a separate grammar production
        // per shape: all four combinations read as "stream?" before a type, which keeps
        // the four kinds of method one rule instead of four.
        bool client_streaming = false;
        bool server_streaming = false;
    };

    struct ServiceSpec {
        std::string name;
        std::vector<MethodSpec> methods;
    };

    struct SchemaSpec {
        std::string package;
        bool has_package = false;
        std::vector<MessageSpec> messages;
        std::vector<EnumSpec> enums;
        std::vector<ServiceSpec> services;
    };

    // -----------------------------------------------------------------------
    // Token helpers
    // -----------------------------------------------------------------------

    bool at(detail::TokenType type) const noexcept { return current_.type == type; }

    bool at_keyword(std::string_view keyword) const noexcept {
        return current_.type == detail::TokenType::IDENTIFIER && current_.text == keyword;
    }

    Expected<void> advance() {
        const Expected<detail::Token> next = lexer_.next();
        if (!next) {
            return next.error();
        }
        current_ = next.value();
        return make_ok();
    }

    Expected<void> expect(detail::TokenType type) {
        if (!at(type)) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        return advance();
    }

    Expected<std::string> read_identifier() {
        if (!at(detail::TokenType::IDENTIFIER)) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        std::string text(current_.text);
        const Expected<void> advanced = advance();
        if (!advanced) {
            return advanced.error();
        }
        return text;
    }

    Expected<std::string> read_dotted_name() {
        Expected<std::string> first = read_identifier();
        if (!first) {
            return first.error();
        }
        std::string name = std::move(first.value());
        while (at(detail::TokenType::DOT)) {
            const Expected<void> consumed_dot = advance();
            if (!consumed_dot) {
                return consumed_dot.error();
            }
            Expected<std::string> part = read_identifier();
            if (!part) {
                return part.error();
            }
            name += '.';
            name += part.value();
        }
        return name;
    }

    Expected<std::int64_t> read_integer() {
        if (!at(detail::TokenType::INTEGER)) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        const std::int64_t value = current_.integer;
        const Expected<void> advanced = advance();
        if (!advanced) {
            return advanced.error();
        }
        return value;
    }

    // -----------------------------------------------------------------------
    // Grammar
    // -----------------------------------------------------------------------

    Expected<void> parse_package() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_dotted_name();
        if (!name) {
            return name.error();
        }
        if (spec_.has_package) {
            return ErrorCode::IDL_DUPLICATE_SYMBOL;
        }
        spec_.has_package = true;
        spec_.package = std::move(name.value());
        return expect(detail::TokenType::SEMICOLON);
    }

    Expected<void> parse_message() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        if (spec_.messages.size() >= IDL_MAX_MESSAGE_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }

        MessageSpec message;
        message.name = std::move(name.value());

        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }

        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (at_keyword("map")) {
                const Expected<void> parsed = parse_map_field(message);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("oneof")) {
                const Expected<void> parsed = parse_oneof(message);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (message.fields.size() >= IDL_MAX_FIELD_COUNT_PER_MESSAGE) {
                return ErrorCode::LIMIT_EXCEEDED;
            }

            FieldSpec field;
            if (at_keyword("optional")) {
                field.label = FieldLabel::OPTIONAL;
            } else if (at_keyword("required")) {
                field.label = FieldLabel::REQUIRED;
            } else if (at_keyword("repeated")) {
                field.label = FieldLabel::REPEATED;
            } else {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            const Expected<void> consumed_label = advance();
            if (!consumed_label) {
                return consumed_label.error();
            }

            Expected<std::string> type = read_dotted_name();
            if (!type) {
                return type.error();
            }
            field.type = std::move(type.value());

            Expected<std::string> field_name = read_identifier();
            if (!field_name) {
                return field_name.error();
            }
            field.name = std::move(field_name.value());

            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }

            Expected<std::int64_t> number = read_integer();
            if (!number) {
                return number.error();
            }
            if (number.value() <= 0 ||
                static_cast<std::uint64_t>(number.value()) > MESSAGE_MAX_FIELD_NUMBER) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            field.number = static_cast<std::uint32_t>(number.value());

            if (at(detail::TokenType::LBRACKET)) {
                const Expected<void> options = parse_options(field);
                if (!options) {
                    return options.error();
                }
            }

            const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
            if (!terminated) {
                return terminated.error();
            }
            message.fields.push_back(std::move(field));
        }

        const Expected<void> closed = expect(detail::TokenType::RBRACE);
        if (!closed) {
            return closed.error();
        }
        spec_.messages.push_back(std::move(message));
        return make_ok();
    }

    Expected<void> parse_options(FieldSpec& field) {
        const Expected<void> opened = expect(detail::TokenType::LBRACKET);
        if (!opened) {
            return opened.error();
        }
        while (!at(detail::TokenType::RBRACKET)) {
            Expected<std::string> option = read_identifier();
            if (!option) {
                return option.error();
            }
            if (option.value() != "packed") {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }
            if (at_keyword("true")) {
                field.packed = true;
            } else if (at_keyword("false")) {
                field.packed = false;
            } else {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            const Expected<void> consumed = advance();
            if (!consumed) {
                return consumed.error();
            }
            if (at(detail::TokenType::COMMA)) {
                const Expected<void> comma = advance();
                if (!comma) {
                    return comma.error();
                }
                continue;
            }
            break;
        }
        return expect(detail::TokenType::RBRACKET);
    }

    // Parses `map<K, V> name = number;` without an explicit label.
    Expected<void> parse_map_field(MessageSpec& message) {
        const Expected<void> consumed_map = advance();
        if (!consumed_map) {
            return consumed_map.error();
        }
        const Expected<void> open_angle = expect(detail::TokenType::LANGLE);
        if (!open_angle) {
            return open_angle.error();
        }
        Expected<std::string> key = read_dotted_name();
        if (!key) {
            return key.error();
        }
        const Expected<void> comma = expect(detail::TokenType::COMMA);
        if (!comma) {
            return comma.error();
        }
        Expected<std::string> value = read_dotted_name();
        if (!value) {
            return value.error();
        }
        const Expected<void> close_angle = expect(detail::TokenType::RANGLE);
        if (!close_angle) {
            return close_angle.error();
        }
        Expected<std::string> field_name = read_identifier();
        if (!field_name) {
            return field_name.error();
        }
        const Expected<void> equals = expect(detail::TokenType::EQUALS);
        if (!equals) {
            return equals.error();
        }
        Expected<std::int64_t> number = read_integer();
        if (!number) {
            return number.error();
        }
        if (number.value() <= 0 ||
            static_cast<std::uint64_t>(number.value()) > MESSAGE_MAX_FIELD_NUMBER) {
            return ErrorCode::IDL_INVALID_FIELD_NUMBER;
        }
        const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
        if (!terminated) {
            return terminated.error();
        }

        FieldSpec field;
        field.is_map = true;
        field.name = std::move(field_name.value());
        field.key_type = std::move(key.value());
        field.value_type = std::move(value.value());
        field.number = static_cast<std::uint32_t>(number.value());
        message.fields.push_back(std::move(field));
        return make_ok();
    }

    // Parses a `oneof name { member; member; }` block. Members share one field
    // number each and are mutually exclusive at runtime.
    Expected<void> parse_oneof(MessageSpec& message) {
        if (message.oneofs.size() >= IDL_MAX_ONEOF_COUNT_PER_MESSAGE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }

        OneofSpec oneof;
        oneof.name = std::move(name.value());
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (oneof.members.size() >= IDL_MAX_ONEOF_MEMBER_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (message.fields.size() >= IDL_MAX_FIELD_COUNT_PER_MESSAGE) {
                return ErrorCode::LIMIT_EXCEEDED;
            }

            Expected<std::string> type = read_dotted_name();
            if (!type) {
                return type.error();
            }
            Expected<std::string> field_name = read_identifier();
            if (!field_name) {
                return field_name.error();
            }
            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }
            Expected<std::int64_t> number = read_integer();
            if (!number) {
                return number.error();
            }
            if (number.value() <= 0 ||
                static_cast<std::uint64_t>(number.value()) > MESSAGE_MAX_FIELD_NUMBER) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
            if (!terminated) {
                return terminated.error();
            }

            FieldSpec member;
            member.type = std::move(type.value());
            member.name = std::move(field_name.value());
            member.number = static_cast<std::uint32_t>(number.value());
            member.oneof_name = oneof.name;
            oneof.members.push_back(member.number);
            message.fields.push_back(std::move(member));
        }

        const Expected<void> closed = expect(detail::TokenType::RBRACE);
        if (!closed) {
            return closed.error();
        }
        message.oneofs.push_back(std::move(oneof));
        return make_ok();
    }

    Expected<void> parse_enum() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        if (spec_.enums.size() >= IDL_MAX_ENUM_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }

        EnumSpec enumeration;
        enumeration.name = std::move(name.value());

        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (enumeration.values.size() >= IDL_MAX_ENUM_VALUE_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            Expected<std::string> value_name = read_identifier();
            if (!value_name) {
                return value_name.error();
            }
            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }
            bool negative = false;
            if (at(detail::TokenType::MINUS)) {
                negative = true;
                const Expected<void> minus = advance();
                if (!minus) {
                    return minus.error();
                }
            }
            Expected<std::int64_t> number = read_integer();
            if (!number) {
                return number.error();
            }
            const std::int64_t magnitude = negative ? -number.value() : number.value();
            if (magnitude < INT32_MIN || magnitude > INT32_MAX) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
            if (!terminated) {
                return terminated.error();
            }
            EnumValueSpec value;
            value.name = std::move(value_name.value());
            value.number = static_cast<std::int32_t>(magnitude);
            enumeration.values.push_back(std::move(value));
        }
        const Expected<void> closed = expect(detail::TokenType::RBRACE);
        if (!closed) {
            return closed.error();
        }
        spec_.enums.push_back(std::move(enumeration));
        return make_ok();
    }

    Expected<void> parse_service() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        if (spec_.services.size() >= IDL_MAX_SERVICE_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }

        ServiceSpec service;
        service.name = std::move(name.value());

        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (service.methods.size() >= IDL_MAX_METHOD_COUNT_PER_SERVICE) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (!at_keyword("rpc")) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            const Expected<void> consumed_rpc = advance();
            if (!consumed_rpc) {
                return consumed_rpc.error();
            }
            Expected<std::string> method_name = read_identifier();
            if (!method_name) {
                return method_name.error();
            }
            const Expected<void> open_request = expect(detail::TokenType::LPAREN);
            if (!open_request) {
                return open_request.error();
            }
            bool client_streaming = false;
            if (at_keyword("stream")) {
                const Expected<void> consumed_stream = advance();
                if (!consumed_stream) {
                    return consumed_stream.error();
                }
                client_streaming = true;
            }
            Expected<std::string> request = read_dotted_name();
            if (!request) {
                return request.error();
            }
            const Expected<void> close_request = expect(detail::TokenType::RPAREN);
            if (!close_request) {
                return close_request.error();
            }
            if (!at_keyword("returns")) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            const Expected<void> consumed_returns = advance();
            if (!consumed_returns) {
                return consumed_returns.error();
            }
            const Expected<void> open_response = expect(detail::TokenType::LPAREN);
            if (!open_response) {
                return open_response.error();
            }
            bool server_streaming = false;
            if (at_keyword("stream")) {
                const Expected<void> consumed_stream = advance();
                if (!consumed_stream) {
                    return consumed_stream.error();
                }
                server_streaming = true;
            }
            Expected<std::string> response = read_dotted_name();
            if (!response) {
                return response.error();
            }
            const Expected<void> close_response = expect(detail::TokenType::RPAREN);
            if (!close_response) {
                return close_response.error();
            }
            const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
            if (!terminated) {
                return terminated.error();
            }

            MethodSpec method;
            method.name = std::move(method_name.value());
            method.request = std::move(request.value());
            method.response = std::move(response.value());
            method.client_streaming = client_streaming;
            method.server_streaming = server_streaming;
            service.methods.push_back(std::move(method));
        }
        const Expected<void> closed = expect(detail::TokenType::RBRACE);
        if (!closed) {
            return closed.error();
        }
        spec_.services.push_back(std::move(service));
        return make_ok();
    }

    // -----------------------------------------------------------------------
    // Descriptor construction
    // -----------------------------------------------------------------------

    Expected<void> build_schema() {
        schema_.clear();
        schema_.package_ = spec_.package;

        // Messages, enums and services share one symbol namespace.
        std::unordered_set<std::string_view> symbols;
        for (const MessageSpec& message : spec_.messages) {
            if (!symbols.insert(message.name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }
        for (const EnumSpec& enumeration : spec_.enums) {
            if (!symbols.insert(enumeration.name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }
        for (const ServiceSpec& service : spec_.services) {
            if (!symbols.insert(service.name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }

        for (std::size_t index = 0; index < spec_.messages.size(); ++index) {
            const MessageSpec& message = spec_.messages[index];
            if (schema_.message_index_.find(message.name) != schema_.message_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            MessageDescriptor descriptor;
            descriptor.name = schema_.intern(message.name);
            schema_.messages_.push_back(descriptor);
            schema_.field_blocks_.emplace_back();
            schema_.message_index_.emplace(schema_.messages_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.enums.size(); ++index) {
            const EnumSpec& enumeration = spec_.enums[index];
            if (schema_.enum_index_.find(enumeration.name) != schema_.enum_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            EnumDescriptor descriptor;
            descriptor.name = schema_.intern(enumeration.name);
            schema_.enums_.push_back(descriptor);
            schema_.enum_value_blocks_.emplace_back();
            schema_.enum_index_.emplace(schema_.enums_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.enums.size(); ++index) {
            const EnumSpec& enumeration = spec_.enums[index];
            std::vector<EnumValueDescriptor>& values = schema_.enum_value_blocks_[index];
            values.reserve(enumeration.values.size());
            std::unordered_set<std::string_view> names;
            for (const EnumValueSpec& value : enumeration.values) {
                const std::string_view name = schema_.intern(value.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                EnumValueDescriptor descriptor;
                descriptor.name = name;
                descriptor.number = value.number;
                values.push_back(descriptor);
            }
            schema_.enums_[index].values = values.data();
            schema_.enums_[index].value_count = values.size();
        }

        // Resolves a user written type name into a descriptor's type and links
        // the message / enum descriptor when applicable.
        auto resolve_type = [&](const std::string& type_name,
                                FieldDescriptor& descriptor) -> Expected<void> {
            FieldType builtin = FieldType::BOOL;
            if (detail::builtin_field_type(type_name, builtin)) {
                descriptor.type = builtin;
                return make_ok();
            }
            const auto message_it = schema_.message_index_.find(type_name);
            const auto enum_it = schema_.enum_index_.find(type_name);
            if (message_it != schema_.message_index_.end()) {
                descriptor.type = FieldType::MESSAGE;
                descriptor.message_type = &schema_.messages_[message_it->second];
                return make_ok();
            }
            if (enum_it != schema_.enum_index_.end()) {
                descriptor.type = FieldType::ENUM;
                descriptor.enum_type = &schema_.enums_[enum_it->second];
                return make_ok();
            }
            return ErrorCode::IDL_UNKNOWN_TYPE;
        };

        for (std::size_t index = 0; index < spec_.messages.size(); ++index) {
            const MessageSpec& message = spec_.messages[index];
            std::vector<FieldDescriptor>& block = schema_.field_blocks_[index];
            block.reserve(message.fields.size());
            std::unordered_set<std::uint32_t> numbers;
            std::unordered_set<std::string_view> names;

            for (const FieldSpec& field : message.fields) {
                FieldDescriptor descriptor;
                descriptor.name = schema_.intern(field.name);
                descriptor.number = field.number;
                descriptor.label = field.label;
                descriptor.packed = field.packed;
                if (!field.oneof_name.empty()) {
                    descriptor.oneof_name = schema_.intern(field.oneof_name);
                }

                if (field.is_map) {
                    FieldType key_builtin = FieldType::BOOL;
                    if (!detail::builtin_field_type(field.key_type, key_builtin) ||
                        !is_map_key_type(key_builtin)) {
                        return ErrorCode::IDL_INVALID_MAP_KEY_TYPE;
                    }

                    FieldDescriptor value_descriptor;
                    const Expected<void> value_resolved =
                        resolve_type(field.value_type, value_descriptor);
                    if (!value_resolved) {
                        return value_resolved.error();
                    }

                    std::vector<FieldDescriptor> entry_fields;
                    FieldDescriptor key_field;
                    key_field.name = schema_.intern("key");
                    key_field.number = 1;
                    key_field.type = key_builtin;
                    key_field.label = FieldLabel::OPTIONAL;
                    entry_fields.push_back(key_field);

                    FieldDescriptor value_field;
                    value_field.name = schema_.intern("value");
                    value_field.number = 2;
                    value_field.type = value_descriptor.type;
                    value_field.message_type = value_descriptor.message_type;
                    value_field.enum_type = value_descriptor.enum_type;
                    value_field.label = FieldLabel::OPTIONAL;
                    entry_fields.push_back(value_field);

                    const std::string entry_name = message.name + "_" + field.name + "_entry";
                    schema_.map_entry_field_blocks_.push_back(std::move(entry_fields));
                    schema_.map_entries_.push_back(MessageDescriptor{});
                    MessageDescriptor& entry = schema_.map_entries_.back();
                    entry.name = schema_.intern(entry_name);
                    entry.fields = schema_.map_entry_field_blocks_.back().data();
                    entry.field_count = 2;

                    descriptor.type = FieldType::MAP;
                    descriptor.message_type = &entry;
                    descriptor.key_type = key_builtin;
                    descriptor.value_type = value_descriptor.type;
                } else {
                    const Expected<void> resolved = resolve_type(field.type, descriptor);
                    if (!resolved) {
                        return resolved.error();
                    }
                    if (!field.oneof_name.empty() && descriptor.type == FieldType::MAP) {
                        return ErrorCode::IDL_INVALID_ONEOF_MEMBER;
                    }
                }

                if (descriptor.packed &&
                    !(descriptor.label == FieldLabel::REPEATED && is_packable(descriptor.type))) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                if (!field.oneof_name.empty() && descriptor.label != FieldLabel::OPTIONAL) {
                    return ErrorCode::IDL_INVALID_ONEOF_MEMBER;
                }
                if (!numbers.insert(descriptor.number).second ||
                    !names.insert(descriptor.name).second) {
                    return ErrorCode::IDL_DUPLICATE_FIELD;
                }
                block.push_back(descriptor);
            }

            std::vector<OneofDescriptor> oneof_descriptors;
            std::vector<std::uint32_t> member_block;
            for (const OneofSpec& oneof : message.oneofs) {
                OneofDescriptor descriptor;
                descriptor.name = schema_.intern(oneof.name);
                const std::size_t start = member_block.size();
                for (const std::uint32_t member_number : oneof.members) {
                    if (block.end() == std::find_if(block.begin(), block.end(),
                                                    [member_number](const FieldDescriptor& f) {
                                                        return f.number == member_number;
                                                    })) {
                        return ErrorCode::IDL_DUPLICATE_FIELD;
                    }
                    member_block.push_back(member_number);
                }
                descriptor.members = member_block.data() + start;
                descriptor.member_count = oneof.members.size();
                oneof_descriptors.push_back(descriptor);
            }
            schema_.oneof_descriptor_blocks_.push_back(std::move(oneof_descriptors));
            schema_.oneof_member_blocks_.push_back(std::move(member_block));

            schema_.messages_[index].fields = block.data();
            schema_.messages_[index].field_count = block.size();
            schema_.messages_[index].oneofs = schema_.oneof_descriptor_blocks_[index].data();
            schema_.messages_[index].oneof_count = schema_.oneof_descriptor_blocks_[index].size();
        }

        for (std::size_t index = 0; index < spec_.services.size(); ++index) {
            const ServiceSpec& service = spec_.services[index];
            if (schema_.service_index_.find(service.name) != schema_.service_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            ServiceDescriptor descriptor;
            descriptor.name = schema_.intern(service.name);
            schema_.services_.push_back(descriptor);
            schema_.method_blocks_.emplace_back();
            schema_.service_index_.emplace(schema_.services_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.services.size(); ++index) {
            const ServiceSpec& service = spec_.services[index];
            std::vector<MethodDescriptor>& methods = schema_.method_blocks_[index];
            methods.reserve(service.methods.size());
            std::unordered_set<std::string_view> names;

            for (const MethodSpec& method : service.methods) {
                const auto request_it = schema_.message_index_.find(method.request);
                if (request_it == schema_.message_index_.end()) {
                    return ErrorCode::IDL_UNKNOWN_TYPE;
                }
                const auto response_it = schema_.message_index_.find(method.response);
                if (response_it == schema_.message_index_.end()) {
                    return ErrorCode::IDL_UNKNOWN_TYPE;
                }
                const std::string_view name = schema_.intern(method.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                MethodDescriptor descriptor;
                descriptor.name = name;
                descriptor.request = &schema_.messages_[request_it->second];
                descriptor.response = &schema_.messages_[response_it->second];
                descriptor.client_streaming = method.client_streaming;
                descriptor.server_streaming = method.server_streaming;
                methods.push_back(descriptor);
            }
            schema_.services_[index].methods = methods.data();
            schema_.services_[index].method_count = methods.size();
        }

        return make_ok();
    }

    detail::Lexer lexer_;
    Schema& schema_;
    detail::Token current_;
    SchemaSpec spec_;
};

// Parses one IDL document into schema. On failure the schema is left cleared.
inline Expected<void> parse_idl(std::string_view source, Schema& schema) {
    if (source.size() > IDL_MAX_SOURCE_SIZE) {
        schema.clear();
        return ErrorCode::LIMIT_EXCEEDED;
    }
    Parser parser(source, schema);
    const Expected<void> parsed = parser.parse();
    if (!parsed) {
        schema.clear();
        return parsed.error();
    }
    return make_ok();
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_PARSER_HPP
