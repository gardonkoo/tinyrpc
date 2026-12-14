#ifndef TINYRPC_IDL_PARSER_HPP
#define TINYRPC_IDL_PARSER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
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
    // A double quoted import path, taken literally: the lexer decodes no escapes, so a path
    // cannot contain a double quote and the token can stay a view into the source.
    STRING,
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

// Hand written IDL lexer: identifiers, decimal integers, punctuation, double quoted paths and
// names, and `//` / `/* */` comments.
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

        if (current == '"') {
            ++offset_;
            const std::size_t start = offset_;
            while (offset_ < source_.size() && source_[offset_] != '"') {
                if (source_[offset_] == '\n') {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                ++offset_;
            }
            if (offset_ >= source_.size()) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            token.type = TokenType::STRING;
            token.text = source_.substr(start, offset_ - start);
            ++offset_;
            return token;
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

// Resolves one `import "path";` directive into the text of that document.
//
// The parser never touches the file system: `request` is the path as written, `importing` is
// the resolved path of the document holding the directive, and `resolved_path` is what the
// loader decided to read. The cycle check and the read-once check both key on that decision,
// so two spellings of one file have to resolve to one string.
using ImportLoader = std::function<Expected<std::string>(
    std::string_view request, std::string_view importing, std::string& resolved_path)>;

// Recursive descent IDL parser.
//
// Grammar:
//   schema  := (import | package | message | enum | service)*
//   import  := "import" string ";"
//   package := "package" dotted_name ";"
//   message := "message" identifier "{" (field | oneof | map_field | reserved)* "}"
//   field   := label type identifier "=" integer ("[" options "]")? ";"
//   label   := "optional" | "required" | "repeated"
//   reserved := "reserved" (range ("," range)* | string ("," string)*) ";"
//   range   := integer ("to" (integer | "max"))?
//   enum    := "enum" identifier "{" (identifier "=" ("-")? integer ";" | reserved)* "}"
//   service := "service" identifier "{" ("rpc" identifier
//                                        "(" "stream"? type ")" "returns"
//                                        "(" "stream"? type ")" ";")* "}"
// `stream` marks the side that may send more than one message, which is the whole
// difference between the four kinds of method; the payload types are ordinary messages
// either way, so nothing below the signature has to know a method streams.
class Parser {
public:
    explicit Parser(std::string_view source) noexcept : lexer_(source) {}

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
            } else if (at_keyword("import")) {
                const Expected<void> parsed = parse_import();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("message")) {
                spec_.saw_declaration = true;
                const Expected<void> parsed = parse_message();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("enum")) {
                spec_.saw_declaration = true;
                const Expected<void> parsed = parse_enum();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("service")) {
                spec_.saw_declaration = true;
                const Expected<void> parsed = parse_service();
                if (!parsed) {
                    return parsed.error();
                }
            } else {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
        }
        return make_ok();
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

    // One inclusive span a `reserved` statement took out of circulation. Signed because an
    // enum may reserve negative numbers; message field numbers are checked against 1..max.
    struct ReservedRangeSpec {
        std::int64_t first = 0;
        std::int64_t last = 0;
    };

    struct MessageSpec {
        std::string name;
        std::vector<FieldSpec> fields;
        std::vector<OneofSpec> oneofs;
        std::vector<ReservedRangeSpec> reserved_ranges;
        std::vector<std::string> reserved_names;

        bool is_reserved_number(std::uint32_t number) const noexcept {
            for (const ReservedRangeSpec& range : reserved_ranges) {
                if (static_cast<std::int64_t>(number) >= range.first &&
                    static_cast<std::int64_t>(number) <= range.last) {
                    return true;
                }
            }
            return false;
        }

        bool is_reserved_name(std::string_view candidate) const noexcept {
            for (const std::string& name : reserved_names) {
                if (name == candidate) {
                    return true;
                }
            }
            return false;
        }
    };

    struct EnumValueSpec {
        std::string name;
        std::int32_t number = 0;
    };

    struct EnumSpec {
        std::string name;
        std::vector<EnumValueSpec> values;
        std::vector<ReservedRangeSpec> reserved_ranges;
        std::vector<std::string> reserved_names;

        bool is_reserved_number(std::int32_t number) const noexcept {
            for (const ReservedRangeSpec& range : reserved_ranges) {
                if (static_cast<std::int64_t>(number) >= range.first &&
                    static_cast<std::int64_t>(number) <= range.last) {
                    return true;
                }
            }
            return false;
        }

        bool is_reserved_name(std::string_view candidate) const noexcept {
            for (const std::string& name : reserved_names) {
                if (name == candidate) {
                    return true;
                }
            }
            return false;
        }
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
        // Directives in the order they were written. They are resolved after the document
        // itself parses, so a syntax error is reported before any file is opened.
        std::vector<std::string> imports;
        // Imports have to precede every declaration; that is what keeps a document's
        // dependency list readable without resolving it.
        bool saw_declaration = false;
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

    // `-` immediately followed by digits, which is how an enum reserves a negative number.
    Expected<std::int64_t> read_signed_integer() {
        bool negative = false;
        if (at(detail::TokenType::MINUS)) {
            negative = true;
            const Expected<void> consumed = advance();
            if (!consumed) {
                return consumed.error();
            }
        }
        Expected<std::int64_t> magnitude = read_integer();
        if (!magnitude) {
            return magnitude.error();
        }
        return negative ? -magnitude.value() : magnitude.value();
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

    // `import "common.idl";` -- a path, never a symbol: what it pulls in is resolved after
    // this document parses, so a broken directive costs no file read.
    Expected<void> parse_import() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        if (spec_.saw_declaration) {
            // An import below a declaration would make the dependency order depend on where
            // the directive sits. Requiring it first keeps every document's dependencies at
            // its top.
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        if (!at(detail::TokenType::STRING)) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        if (current_.text.empty() || current_.text.size() > IDL_MAX_IMPORT_PATH_LENGTH) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        if (spec_.imports.size() >= IDL_MAX_IMPORT_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::string request(current_.text);
        const Expected<void> advanced = advance();
        if (!advanced) {
            return advanced.error();
        }
        spec_.imports.push_back(std::move(request));
        return expect(detail::TokenType::SEMICOLON);
    }

    // `reserved 2, 9 to 11, 100 to max;` -- `max` is the field number cap for a message and
    // INT32_MAX for an enum, so one production serves both.
    Expected<void> parse_reserved_ranges(std::vector<ReservedRangeSpec>& ranges,
                                         std::int64_t lowest, std::int64_t highest) {
        while (true) {
            if (ranges.size() >= IDL_MAX_RESERVED_RANGE_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            Expected<std::int64_t> first = read_signed_integer();
            if (!first) {
                return first.error();
            }
            std::int64_t last = first.value();
            if (at_keyword("to")) {
                const Expected<void> consumed_to = advance();
                if (!consumed_to) {
                    return consumed_to.error();
                }
                if (at_keyword("max")) {
                    const Expected<void> consumed_max = advance();
                    if (!consumed_max) {
                        return consumed_max.error();
                    }
                    last = highest;
                } else {
                    Expected<std::int64_t> read_last = read_signed_integer();
                    if (!read_last) {
                        return read_last.error();
                    }
                    last = read_last.value();
                }
            }
            if (first.value() < lowest || last > highest || last < first.value()) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            ReservedRangeSpec range;
            range.first = first.value();
            range.last = last;
            ranges.push_back(range);
            if (!at(detail::TokenType::COMMA)) {
                break;
            }
            const Expected<void> comma = advance();
            if (!comma) {
                return comma.error();
            }
        }
        return expect(detail::TokenType::SEMICOLON);
    }

    // `reserved "old_name", "older_name";`
    Expected<void> parse_reserved_names(std::vector<std::string>& names) {
        while (true) {
            if (names.size() >= IDL_MAX_RESERVED_NAME_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (!at(detail::TokenType::STRING)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (current_.text.empty() || current_.text.size() > IDL_MAX_IDENTIFIER_LENGTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            names.emplace_back(current_.text);
            const Expected<void> advanced = advance();
            if (!advanced) {
                return advanced.error();
            }
            if (!at(detail::TokenType::COMMA)) {
                break;
            }
            const Expected<void> comma = advance();
            if (!comma) {
                return comma.error();
            }
        }
        return expect(detail::TokenType::SEMICOLON);
    }

    Expected<void> parse_reserved(MessageSpec& message) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        if (at(detail::TokenType::STRING)) {
            return parse_reserved_names(message.reserved_names);
        }
        return parse_reserved_ranges(message.reserved_ranges, 1,
                                     static_cast<std::int64_t>(MESSAGE_MAX_FIELD_NUMBER));
    }

    Expected<void> parse_reserved_enum(EnumSpec& enumeration) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        if (at(detail::TokenType::STRING)) {
            return parse_reserved_names(enumeration.reserved_names);
        }
        return parse_reserved_ranges(enumeration.reserved_ranges, INT32_MIN, INT32_MAX);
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
            if (at_keyword("reserved")) {
                const Expected<void> parsed = parse_reserved(message);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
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
            if (at_keyword("reserved")) {
                const Expected<void> parsed = parse_reserved_enum(enumeration);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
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

    Expected<void> build(Schema& schema) {
        schema.clear();
        schema.package_ = spec_.package;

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
            if (schema.message_index_.find(message.name) != schema.message_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            MessageDescriptor descriptor;
            descriptor.name = schema.intern(message.name);
            schema.messages_.push_back(descriptor);
            schema.field_blocks_.emplace_back();
            schema.reserved_range_blocks_.emplace_back();
            schema.reserved_name_blocks_.emplace_back();
            schema.message_index_.emplace(schema.messages_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.enums.size(); ++index) {
            const EnumSpec& enumeration = spec_.enums[index];
            if (schema.enum_index_.find(enumeration.name) != schema.enum_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            EnumDescriptor descriptor;
            descriptor.name = schema.intern(enumeration.name);
            schema.enums_.push_back(descriptor);
            schema.enum_value_blocks_.emplace_back();
            schema.enum_reserved_range_blocks_.emplace_back();
            schema.enum_reserved_name_blocks_.emplace_back();
            schema.enum_index_.emplace(schema.enums_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.enums.size(); ++index) {
            const EnumSpec& enumeration = spec_.enums[index];
            std::vector<EnumValueDescriptor>& values = schema.enum_value_blocks_[index];
            values.reserve(enumeration.values.size());
            std::unordered_set<std::string_view> names;
            for (const EnumValueSpec& value : enumeration.values) {
                const std::string_view name = schema.intern(value.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                EnumValueDescriptor descriptor;
                descriptor.name = name;
                descriptor.number = value.number;
                values.push_back(descriptor);
            }
            for (const EnumValueDescriptor& value : values) {
                if (enumeration.is_reserved_number(value.number) ||
                    enumeration.is_reserved_name(value.name)) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
            }
            std::vector<ReservedEnumRange>& enum_ranges = schema.enum_reserved_range_blocks_[index];
            enum_ranges.reserve(enumeration.reserved_ranges.size());
            for (const ReservedRangeSpec& range : enumeration.reserved_ranges) {
                for (const ReservedEnumRange& known : enum_ranges) {
                    if (range.first <= static_cast<std::int64_t>(known.last) &&
                        static_cast<std::int64_t>(known.first) <= range.last) {
                        return ErrorCode::IDL_RESERVED_CONFLICT;
                    }
                }
                ReservedEnumRange entry;
                entry.first = static_cast<std::int32_t>(range.first);
                entry.last = static_cast<std::int32_t>(range.last);
                enum_ranges.push_back(entry);
            }
            std::vector<std::string_view>& enum_names = schema.enum_reserved_name_blocks_[index];
            enum_names.reserve(enumeration.reserved_names.size());
            for (const std::string& name : enumeration.reserved_names) {
                const std::string_view interned = schema.intern(name);
                if (std::find(enum_names.begin(), enum_names.end(), interned) != enum_names.end()) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
                enum_names.push_back(interned);
            }
            schema.enums_[index].reserved_ranges = schema.enum_reserved_range_blocks_[index].data();
            schema.enums_[index].reserved_range_count =
                schema.enum_reserved_range_blocks_[index].size();
            schema.enums_[index].reserved_names = schema.enum_reserved_name_blocks_[index].data();
            schema.enums_[index].reserved_name_count =
                schema.enum_reserved_name_blocks_[index].size();
            schema.enums_[index].values = values.data();
            schema.enums_[index].value_count = values.size();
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
            const auto message_it = schema.message_index_.find(type_name);
            const auto enum_it = schema.enum_index_.find(type_name);
            if (message_it != schema.message_index_.end()) {
                descriptor.type = FieldType::MESSAGE;
                descriptor.message_type = &schema.messages_[message_it->second];
                return make_ok();
            }
            if (enum_it != schema.enum_index_.end()) {
                descriptor.type = FieldType::ENUM;
                descriptor.enum_type = &schema.enums_[enum_it->second];
                return make_ok();
            }
            return ErrorCode::IDL_UNKNOWN_TYPE;
        };

        for (std::size_t index = 0; index < spec_.messages.size(); ++index) {
            const MessageSpec& message = spec_.messages[index];
            std::vector<FieldDescriptor>& block = schema.field_blocks_[index];
            block.reserve(message.fields.size());
            std::unordered_set<std::uint32_t> numbers;
            std::unordered_set<std::string_view> names;

            for (const FieldSpec& field : message.fields) {
                FieldDescriptor descriptor;
                descriptor.name = schema.intern(field.name);
                descriptor.number = field.number;
                descriptor.label = field.label;
                descriptor.packed = field.packed;
                if (!field.oneof_name.empty()) {
                    descriptor.oneof_name = schema.intern(field.oneof_name);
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
                    key_field.name = schema.intern("key");
                    key_field.number = 1;
                    key_field.type = key_builtin;
                    key_field.label = FieldLabel::OPTIONAL;
                    entry_fields.push_back(key_field);

                    FieldDescriptor value_field;
                    value_field.name = schema.intern("value");
                    value_field.number = 2;
                    value_field.type = value_descriptor.type;
                    value_field.message_type = value_descriptor.message_type;
                    value_field.enum_type = value_descriptor.enum_type;
                    value_field.label = FieldLabel::OPTIONAL;
                    entry_fields.push_back(value_field);

                    const std::string entry_name = message.name + "_" + field.name + "_entry";
                    schema.map_entry_field_blocks_.push_back(std::move(entry_fields));
                    schema.map_entries_.push_back(MessageDescriptor{});
                    MessageDescriptor& entry = schema.map_entries_.back();
                    entry.name = schema.intern(entry_name);
                    entry.fields = schema.map_entry_field_blocks_.back().data();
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

            // `reserved` is only worth having if it is enforced here: a field that reuses a
            // retired number, or a new field that takes a retired name, is exactly the
            // mistake the list exists to catch.
            for (const FieldDescriptor& field : block) {
                if (message.is_reserved_number(field.number) ||
                    message.is_reserved_name(field.name)) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
            }
            for (const OneofSpec& oneof : message.oneofs) {
                // A group name shares the field namespace, so it is reserved the same way.
                if (message.is_reserved_name(oneof.name)) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
            }

            std::vector<ReservedRange>& reserved_ranges = schema.reserved_range_blocks_[index];
            reserved_ranges.reserve(message.reserved_ranges.size());
            for (const ReservedRangeSpec& range : message.reserved_ranges) {
                for (const ReservedRange& known : reserved_ranges) {
                    if (range.first <= static_cast<std::int64_t>(known.last) &&
                        static_cast<std::int64_t>(known.first) <= range.last) {
                        // Two overlapping spans are a list that says one thing twice.
                        return ErrorCode::IDL_RESERVED_CONFLICT;
                    }
                }
                ReservedRange entry;
                entry.first = static_cast<std::uint32_t>(range.first);
                entry.last = static_cast<std::uint32_t>(range.last);
                reserved_ranges.push_back(entry);
            }

            std::vector<std::string_view>& reserved_names = schema.reserved_name_blocks_[index];
            reserved_names.reserve(message.reserved_names.size());
            for (const std::string& name : message.reserved_names) {
                const std::string_view interned = schema.intern(name);
                if (std::find(reserved_names.begin(), reserved_names.end(), interned) !=
                    reserved_names.end()) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
                reserved_names.push_back(interned);
            }

            std::vector<OneofDescriptor> oneof_descriptors;
            std::vector<std::uint32_t> member_block;
            for (const OneofSpec& oneof : message.oneofs) {
                OneofDescriptor descriptor;
                descriptor.name = schema.intern(oneof.name);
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
            schema.oneof_descriptor_blocks_.push_back(std::move(oneof_descriptors));
            schema.oneof_member_blocks_.push_back(std::move(member_block));

            schema.messages_[index].reserved_ranges = schema.reserved_range_blocks_[index].data();
            schema.messages_[index].reserved_range_count =
                schema.reserved_range_blocks_[index].size();
            schema.messages_[index].reserved_names = schema.reserved_name_blocks_[index].data();
            schema.messages_[index].reserved_name_count =
                schema.reserved_name_blocks_[index].size();
            schema.messages_[index].fields = block.data();
            schema.messages_[index].field_count = block.size();
            schema.messages_[index].oneofs = schema.oneof_descriptor_blocks_[index].data();
            schema.messages_[index].oneof_count = schema.oneof_descriptor_blocks_[index].size();
        }

        for (std::size_t index = 0; index < spec_.services.size(); ++index) {
            const ServiceSpec& service = spec_.services[index];
            if (schema.service_index_.find(service.name) != schema.service_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            ServiceDescriptor descriptor;
            descriptor.name = schema.intern(service.name);
            schema.services_.push_back(descriptor);
            schema.method_blocks_.emplace_back();
            schema.service_index_.emplace(schema.services_.back().name, index);
        }

        for (std::size_t index = 0; index < spec_.services.size(); ++index) {
            const ServiceSpec& service = spec_.services[index];
            std::vector<MethodDescriptor>& methods = schema.method_blocks_[index];
            methods.reserve(service.methods.size());
            std::unordered_set<std::string_view> names;

            for (const MethodSpec& method : service.methods) {
                const auto request_it = schema.message_index_.find(method.request);
                if (request_it == schema.message_index_.end()) {
                    return ErrorCode::IDL_UNKNOWN_TYPE;
                }
                const auto response_it = schema.message_index_.find(method.response);
                if (response_it == schema.message_index_.end()) {
                    return ErrorCode::IDL_UNKNOWN_TYPE;
                }
                const std::string_view name = schema.intern(method.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                MethodDescriptor descriptor;
                descriptor.name = name;
                descriptor.request = &schema.messages_[request_it->second];
                descriptor.response = &schema.messages_[response_it->second];
                descriptor.client_streaming = method.client_streaming;
                descriptor.server_streaming = method.server_streaming;
                methods.push_back(descriptor);
            }
            schema.services_[index].methods = methods.data();
            schema.services_[index].method_count = methods.size();
        }

        return make_ok();
    }

    // One document plus everything it imported, kept in dependency order: a document's
    // imports merge before the document itself, so a descriptor in the merged schema may
    // point at a type another file declared.
    struct LoadState {
        SchemaSpec merged;
        // Resolved paths on the current include stack: a repeat here is a cycle.
        std::unordered_set<std::string> on_stack;
        // Resolved paths already merged: a diamond import is read once.
        std::unordered_set<std::string> loaded;
        std::size_t documents = 0;
    };

    static Expected<void> load(std::string_view source, std::string_view origin,
                               const ImportLoader& loader, LoadState& state, std::size_t depth) {
        if (depth > IDL_MAX_IMPORT_DEPTH) {
            return ErrorCode::IDL_IMPORT_FAILED;
        }
        if (origin.empty() || source.size() > IDL_MAX_SOURCE_SIZE) {
            return ErrorCode::IDL_IMPORT_FAILED;
        }
        const std::string key(origin);
        if (state.on_stack.find(key) != state.on_stack.end()) {
            return ErrorCode::IDL_IMPORT_FAILED;
        }
        if (state.loaded.find(key) != state.loaded.end()) {
            return make_ok();
        }
        if (state.documents >= IDL_MAX_IMPORT_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        ++state.documents;

        Parser parser(source);
        const Expected<void> parsed = parser.parse();
        if (!parsed) {
            return parsed.error();
        }

        // Imports run before the document merges, which is what puts a dependency ahead of
        // the file that needs it.
        state.on_stack.insert(key);
        for (const std::string& request : parser.spec_.imports) {
            if (!loader) {
                // A document with imports needs a loader: without one the import is an
                // error rather than a silent hole in the schema.
                return ErrorCode::IDL_IMPORT_FAILED;
            }
            std::string resolved;
            Expected<std::string> text = loader(request, origin, resolved);
            if (!text) {
                return text.error();
            }
            const Expected<void> nested = load(text.value(), resolved, loader, state, depth + 1);
            if (!nested) {
                return nested.error();
            }
        }
        state.on_stack.erase(key);

        if (parser.spec_.has_package) {
            // One schema has one package: two documents that disagree are two schemas.
            if (state.merged.has_package && state.merged.package != parser.spec_.package) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            state.merged.has_package = true;
            state.merged.package = parser.spec_.package;
        }
        for (MessageSpec& message : parser.spec_.messages) {
            if (state.merged.messages.size() >= IDL_MAX_MESSAGE_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            state.merged.messages.push_back(std::move(message));
        }
        for (EnumSpec& enumeration : parser.spec_.enums) {
            if (state.merged.enums.size() >= IDL_MAX_ENUM_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            state.merged.enums.push_back(std::move(enumeration));
        }
        for (ServiceSpec& service : parser.spec_.services) {
            if (state.merged.services.size() >= IDL_MAX_SERVICE_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            state.merged.services.push_back(std::move(service));
        }
        state.loaded.insert(key);
        return make_ok();
    }

public:
    // Multi-document entry point: parses `source`, pulls in every import through `loader`,
    // and builds one schema from all of them. On failure the schema is left cleared.
    static Expected<void> parse_document(std::string_view source, std::string_view origin,
                                         const ImportLoader& loader, Schema& schema) {
        schema.clear();
        if (source.size() > IDL_MAX_SOURCE_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        LoadState state;
        const Expected<void> loaded = load(source, origin, loader, state, 0);
        if (!loaded) {
            return loaded.error();
        }
        Parser builder{std::string_view()};
        builder.spec_ = std::move(state.merged);
        const Expected<void> built = builder.build(schema);
        if (!built) {
            schema.clear();
            return built.error();
        }
        return make_ok();
    }

private:
    detail::Lexer lexer_;
    detail::Token current_;
    SchemaSpec spec_;
};

// Parses one IDL document into schema. An `import` directive has nowhere to resolve without
// a loader, so a document that carries one fails with IDL_IMPORT_FAILED here; the overload
// below, or `parse_idl_file` in `tinyrpc/idl/loader.hpp`, reads a tree of files.
inline Expected<void> parse_idl(std::string_view source, Schema& schema) {
    return Parser::parse_document(source, std::string_view("inline.idl"), ImportLoader{}, schema);
}

// Parses `source` and everything it imports. `origin` names this document for the cycle check
// and is what the loader sees as the importing path.
inline Expected<void> parse_idl(std::string_view source, std::string_view origin,
                                const ImportLoader& loader, Schema& schema) {
    return Parser::parse_document(source, origin, loader, schema);
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_PARSER_HPP
