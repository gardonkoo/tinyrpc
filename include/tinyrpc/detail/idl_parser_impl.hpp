#ifndef TINYRPC_DETAIL_IDL_PARSER_IMPL_HPP
#define TINYRPC_DETAIL_IDL_PARSER_IMPL_HPP

// Bodies for tinyrpc/idl/parser.hpp. Included by src/idl/parser.cpp once when the
// core is compiled, and by the public header itself when TINYRPC_HEADER_ONLY is set:
// see tinyrpc/detail/core_inline.hpp for why the macro exists.

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/parser.hpp"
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
    COLON,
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
            case ':':
                ++offset_;
                token.type = TokenType::COLON;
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
            const std::size_t start = offset_;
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
            token.text = source_.substr(start, offset_ - start);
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

        bool saw_statement = false;
        while (!at(detail::TokenType::END)) {
            if (at_keyword("syntax")) {
                if (spec_.has_syntax || saw_statement) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                const Expected<void> parsed = parse_syntax();
                if (!parsed) {
                    return parsed.error();
                }
                saw_statement = true;
            } else if (at_keyword("option")) {
                saw_statement = true;
                const Expected<void> parsed = parse_option_statement(nullptr);
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("package")) {
                saw_statement = true;
                const Expected<void> parsed = parse_package();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("import")) {
                saw_statement = true;
                const Expected<void> parsed = parse_import();
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("message")) {
                saw_statement = true;
                spec_.saw_declaration = true;
                const Expected<void> parsed = parse_message(&spec_.messages, std::string());
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("enum")) {
                saw_statement = true;
                spec_.saw_declaration = true;
                const Expected<void> parsed = parse_enum(&spec_.enums, std::string());
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("extend")) {
                saw_statement = true;
                spec_.saw_declaration = true;
                const Expected<void> parsed =
                    parse_extend(spec_.extends, std::string(), spec_.syntax);
                if (!parsed) {
                    return parsed.error();
                }
            } else if (at_keyword("service")) {
                saw_statement = true;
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
        std::string scope;
        FieldLabel label = FieldLabel::OPTIONAL;
        std::uint32_t number = 0;
        bool packed = false;
        bool has_packed = false;
        bool borrowed = false;
        bool has_borrowed = false;
        bool has_default = false;
        std::string default_value;
        bool is_map = false;
        bool is_group = false;
        bool implicit = false;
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

    struct EnumValueSpec {
        std::string name;
        std::int32_t number = 0;
    };

    struct EnumSpec {
        std::string name;
        std::string scope;
        IdlSyntax syntax = IdlSyntax::PROTO2;
        std::size_t file_id = 0;
        bool allow_alias = false;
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

    struct ExtendSpec {
        std::string target;
        std::string scope;
        std::size_t file_id = 0;
        std::vector<FieldSpec> fields;
    };

    struct MessageSpec {
        std::string name;
        std::string scope;
        IdlSyntax syntax = IdlSyntax::PROTO2;
        std::size_t file_id = 0;
        std::vector<FieldSpec> fields;
        std::vector<OneofSpec> oneofs;
        std::vector<ReservedRangeSpec> reserved_ranges;
        std::vector<std::string> reserved_names;
        std::vector<ReservedRangeSpec> extension_ranges;
        std::vector<MessageSpec> nested_messages;
        std::vector<EnumSpec> nested_enums;
        std::vector<ExtendSpec> extends;

        std::string full_name() const { return scope.empty() ? name : scope + "." + name; }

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
        std::size_t file_id = 0;
        std::vector<MethodSpec> methods;
    };

    enum class ImportKind : std::uint8_t { NORMAL, PUBLIC, WEAK };

    struct ImportSpec {
        std::string path;
        ImportKind kind = ImportKind::NORMAL;
    };

    struct FileSpec {
        // (target document id, import modifier) pairs recorded by the loader.
        std::vector<std::pair<std::size_t, ImportKind>> imports;
    };

    struct SchemaSpec {
        std::string package;
        bool has_package = false;
        IdlSyntax syntax = IdlSyntax::PROTO2;
        bool has_syntax = false;
        // Directives in the order they were written. They are resolved after the document
        // itself parses, so a syntax error is reported before any file is opened.
        std::vector<ImportSpec> imports;
        // Imports have to precede every declaration; that is what keeps a document's
        // dependency list readable without resolving it.
        bool saw_declaration = false;
        std::size_t total_messages = 0;
        std::size_t total_enums = 0;
        std::vector<MessageSpec> messages;
        std::vector<EnumSpec> enums;
        std::vector<ServiceSpec> services;
        std::vector<ExtendSpec> extends;
        std::vector<FileSpec> files;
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

    Expected<std::string> read_type_name() {
        bool absolute = false;
        if (at(detail::TokenType::DOT)) {
            absolute = true;
            const Expected<void> dot = advance();
            if (!dot) {
                return dot.error();
            }
        }
        Expected<std::string> name = read_dotted_name();
        if (!name) {
            return name.error();
        }
        if (absolute) {
            name.value().insert(name.value().begin(), '.');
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

    static bool is_legal_field_number(std::int64_t number) noexcept {
        if (number <= 0 || static_cast<std::uint64_t>(number) > MESSAGE_MAX_FIELD_NUMBER) {
            return false;
        }
        const auto reserved = static_cast<std::uint64_t>(number);
        return reserved < MESSAGE_RESERVED_FIELD_NUMBER_FIRST ||
               reserved > MESSAGE_RESERVED_FIELD_NUMBER_LAST;
    }

    // Option names are either identifiers (possibly dotted) or a parenthesised extension
    // name such as `(my.package.extension)` followed by optional dotted suffixes.
    Expected<std::string> read_option_name() {
        std::string name;
        if (at(detail::TokenType::LPAREN)) {
            name.push_back('(');
            const Expected<void> opened = advance();
            if (!opened) {
                return opened.error();
            }
            if (at(detail::TokenType::DOT)) {
                name.push_back('.');
                const Expected<void> dot = advance();
                if (!dot) {
                    return dot.error();
                }
            }
            Expected<std::string> extension = read_dotted_name();
            if (!extension) {
                return extension.error();
            }
            name += extension.value();
            if (!at(detail::TokenType::RPAREN)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            name.push_back(')');
            const Expected<void> closed = advance();
            if (!closed) {
                return closed.error();
            }
        } else {
            Expected<std::string> first = read_identifier();
            if (!first) {
                return first.error();
            }
            name = std::move(first.value());
        }
        while (at(detail::TokenType::DOT)) {
            const Expected<void> dot = advance();
            if (!dot) {
                return dot.error();
            }
            Expected<std::string> part = read_identifier();
            if (!part) {
                return part.error();
            }
            name.push_back('.');
            name += part.value();
        }
        return name;
    }

    Expected<bool> read_bool_option_value() {
        if (at_keyword("true")) {
            const Expected<void> advanced = advance();
            if (!advanced) {
                return advanced.error();
            }
            return true;
        }
        if (at_keyword("false")) {
            const Expected<void> advanced = advance();
            if (!advanced) {
                return advanced.error();
            }
            return false;
        }
        return ErrorCode::IDL_SYNTAX_ERROR;
    }

    std::string token_text(const detail::Token& token) const {
        switch (token.type) {
            case detail::TokenType::IDENTIFIER:
            case detail::TokenType::INTEGER:
                return std::string(token.text);
            case detail::TokenType::STRING:
                return "\"" + std::string(token.text) + "\"";
            case detail::TokenType::LBRACE:
                return "{";
            case detail::TokenType::RBRACE:
                return "}";
            case detail::TokenType::LPAREN:
                return "(";
            case detail::TokenType::RPAREN:
                return ")";
            case detail::TokenType::LBRACKET:
                return "[";
            case detail::TokenType::RBRACKET:
                return "]";
            case detail::TokenType::LANGLE:
                return "<";
            case detail::TokenType::RANGLE:
                return ">";
            case detail::TokenType::EQUALS:
                return "=";
            case detail::TokenType::SEMICOLON:
                return ";";
            case detail::TokenType::COMMA:
                return ",";
            case detail::TokenType::DOT:
                return ".";
            case detail::TokenType::MINUS:
                return "-";
            case detail::TokenType::COLON:
                return ":";
            case detail::TokenType::END:
                break;
        }
        return {};
    }

    // Consumes one option value. `stop1`/`stop2` are the delimiters the caller owns: `;` for
    // an option statement, `,`/`]` for a field option. Nested braces, brackets and
    // parentheses are tracked so an aggregate value can contain those punctuation marks.
    Expected<std::string> consume_option_value(detail::TokenType stop1, detail::TokenType stop2) {
        std::string raw;
        std::size_t brace_depth = 0;
        std::size_t bracket_depth = 0;
        std::size_t paren_depth = 0;
        bool consumed = false;
        while (!at(detail::TokenType::END)) {
            if (brace_depth == 0 && bracket_depth == 0 && paren_depth == 0 &&
                (at(stop1) || at(stop2))) {
                break;
            }
            if (at(detail::TokenType::LBRACE)) {
                ++brace_depth;
            } else if (at(detail::TokenType::RBRACE)) {
                if (brace_depth == 0) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                --brace_depth;
            } else if (at(detail::TokenType::LBRACKET)) {
                ++bracket_depth;
            } else if (at(detail::TokenType::RBRACKET)) {
                if (bracket_depth == 0) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                --bracket_depth;
            } else if (at(detail::TokenType::LPAREN)) {
                ++paren_depth;
            } else if (at(detail::TokenType::RPAREN)) {
                if (paren_depth == 0) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                --paren_depth;
            }
            raw += token_text(current_);
            consumed = true;
            const Expected<void> advanced = advance();
            if (!advanced) {
                return advanced.error();
            }
        }
        if (!consumed || at(detail::TokenType::END) || brace_depth != 0 || bracket_depth != 0 ||
            paren_depth != 0) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        return raw;
    }

    Expected<void> parse_option_statement(EnumSpec* enumeration) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_option_name();
        if (!name) {
            return name.error();
        }
        const Expected<void> equals = expect(detail::TokenType::EQUALS);
        if (!equals) {
            return equals.error();
        }
        if (enumeration != nullptr && name.value() == "allow_alias") {
            Expected<bool> value = read_bool_option_value();
            if (!value) {
                return value.error();
            }
            enumeration->allow_alias = value.value();
        } else {
            Expected<std::string> value =
                consume_option_value(detail::TokenType::SEMICOLON, detail::TokenType::END);
            if (!value) {
                return value.error();
            }
        }
        return expect(detail::TokenType::SEMICOLON);
    }

    // -----------------------------------------------------------------------
    // Grammar
    // -----------------------------------------------------------------------

    Expected<void> parse_syntax() {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        const Expected<void> equals = expect(detail::TokenType::EQUALS);
        if (!equals) {
            return equals.error();
        }
        if (!at(detail::TokenType::STRING)) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        const std::string_view value = current_.text;
        if (value != "proto2" && value != "proto3") {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        spec_.syntax = value == "proto3" ? IdlSyntax::PROTO3 : IdlSyntax::PROTO2;
        spec_.has_syntax = true;
        const Expected<void> advanced = advance();
        if (!advanced) {
            return advanced.error();
        }
        return expect(detail::TokenType::SEMICOLON);
    }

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

    // `import "common.idl";`, `import public "x.idl";` or `import weak "x.idl";` -- a path,
    // never a symbol: what it pulls in is resolved after this document parses, so a broken
    // directive costs no file read.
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
        ImportKind kind = ImportKind::NORMAL;
        if (at_keyword("public")) {
            kind = ImportKind::PUBLIC;
            const Expected<void> modifier = advance();
            if (!modifier) {
                return modifier.error();
            }
        } else if (at_keyword("weak")) {
            kind = ImportKind::WEAK;
            const Expected<void> modifier = advance();
            if (!modifier) {
                return modifier.error();
            }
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
        ImportSpec import;
        import.path.assign(current_.text);
        import.kind = kind;
        const Expected<void> advanced = advance();
        if (!advanced) {
            return advanced.error();
        }
        spec_.imports.push_back(std::move(import));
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

    Expected<void> parse_extensions(MessageSpec& message) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        if (message.syntax != IdlSyntax::PROTO2) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        while (true) {
            if (message.extension_ranges.size() >= IDL_MAX_RESERVED_RANGE_COUNT) {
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
                    last = static_cast<std::int64_t>(MESSAGE_MAX_FIELD_NUMBER);
                } else {
                    Expected<std::int64_t> read_last = read_signed_integer();
                    if (!read_last) {
                        return read_last.error();
                    }
                    last = read_last.value();
                }
            }
            if (first.value() < 1 || last > static_cast<std::int64_t>(MESSAGE_MAX_FIELD_NUMBER) ||
                last < first.value()) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            // Extension numbers may not use the protocol-reserved 19000..19999 block.
            if (first.value() <= static_cast<std::int64_t>(MESSAGE_RESERVED_FIELD_NUMBER_LAST) &&
                last >= static_cast<std::int64_t>(MESSAGE_RESERVED_FIELD_NUMBER_FIRST)) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            for (const ReservedRangeSpec& known : message.extension_ranges) {
                if (first.value() <= known.last && known.first <= last) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
            }
            ReservedRangeSpec range;
            range.first = first.value();
            range.last = last;
            message.extension_ranges.push_back(range);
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

    Expected<void> parse_group_field(MessageSpec& owner, FieldLabel label,
                                     const std::string& scope) {
        if (owner.syntax != IdlSyntax::PROTO2) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        const Expected<void> consumed = advance();  // `group`
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> group_name = read_identifier();
        if (!group_name) {
            return group_name.error();
        }
        if (group_name.value().empty() || group_name.value().front() < 'A' ||
            group_name.value().front() > 'Z') {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        const Expected<void> equals = expect(detail::TokenType::EQUALS);
        if (!equals) {
            return equals.error();
        }
        Expected<std::int64_t> number = read_integer();
        if (!number) {
            return number.error();
        }
        if (!is_legal_field_number(number.value())) {
            return ErrorCode::IDL_INVALID_FIELD_NUMBER;
        }
        if (spec_.total_messages >= IDL_MAX_MESSAGE_COUNT ||
            owner.fields.size() >= IDL_MAX_FIELD_COUNT_PER_MESSAGE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        ++spec_.total_messages;
        MessageSpec group;
        group.name = std::move(group_name.value());
        group.scope = scope;
        group.syntax = owner.syntax;
        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        const Expected<void> body = parse_message_body(group);
        if (!body) {
            return body.error();
        }

        FieldSpec field;
        field.name = group.name;
        for (char& character : field.name) {
            if (character >= 'A' && character <= 'Z') {
                character = static_cast<char>(character - 'A' + 'a');
            }
        }
        field.type = group.name;
        field.scope = scope;
        field.label = label;
        field.number = static_cast<std::uint32_t>(number.value());
        field.is_group = true;
        owner.nested_messages.push_back(std::move(group));
        owner.fields.push_back(std::move(field));
        return make_ok();
    }

    Expected<void> parse_extend(std::vector<ExtendSpec>& sink, const std::string& scope,
                                IdlSyntax syntax) {
        const Expected<void> consumed = advance();  // `extend`
        if (!consumed) {
            return consumed.error();
        }
        if (syntax != IdlSyntax::PROTO2) {
            return ErrorCode::IDL_SYNTAX_ERROR;
        }
        Expected<std::string> target = read_type_name();
        if (!target) {
            return target.error();
        }
        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        ExtendSpec extension;
        extension.target = std::move(target.value());
        extension.scope = scope;
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (extension.fields.size() >= IDL_MAX_FIELD_COUNT_PER_MESSAGE) {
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
            if (at_keyword("group")) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            Expected<std::string> type = read_type_name();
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
            if (!is_legal_field_number(number.value())) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            field.number = static_cast<std::uint32_t>(number.value());
            field.scope = scope;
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
            extension.fields.push_back(std::move(field));
        }
        const Expected<void> closed = expect(detail::TokenType::RBRACE);
        if (!closed) {
            return closed.error();
        }
        sink.push_back(std::move(extension));
        return make_ok();
    }

    Expected<void> parse_message_body(MessageSpec& message) {
        const std::string scope = message.full_name();
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (at_keyword("option")) {
                const Expected<void> parsed = parse_option_statement(nullptr);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("reserved")) {
                const Expected<void> parsed = parse_reserved(message);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("extensions")) {
                const Expected<void> parsed = parse_extensions(message);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("extend")) {
                const Expected<void> parsed = parse_extend(message.extends, scope, message.syntax);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("message")) {
                const Expected<void> parsed = parse_message(&message.nested_messages, scope);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
            }
            if (at_keyword("enum")) {
                const Expected<void> parsed = parse_enum(&message.nested_enums, scope);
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
            bool has_label = false;
            if (at_keyword("optional")) {
                field.label = FieldLabel::OPTIONAL;
                has_label = true;
            } else if (at_keyword("required")) {
                if (message.syntax == IdlSyntax::PROTO3) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                field.label = FieldLabel::REQUIRED;
                has_label = true;
            } else if (at_keyword("repeated")) {
                field.label = FieldLabel::REPEATED;
                has_label = true;
            }
            if (has_label) {
                const Expected<void> consumed_label = advance();
                if (!consumed_label) {
                    return consumed_label.error();
                }
                if (at_keyword("group")) {
                    const Expected<void> parsed = parse_group_field(message, field.label, scope);
                    if (!parsed) {
                        return parsed.error();
                    }
                    continue;
                }
            } else {
                if (message.syntax != IdlSyntax::PROTO3) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                field.label = FieldLabel::OPTIONAL;
                field.implicit = true;
            }

            Expected<std::string> type = read_type_name();
            if (!type) {
                return type.error();
            }
            field.type = std::move(type.value());

            Expected<std::string> field_name = read_identifier();
            if (!field_name) {
                return field_name.error();
            }
            field.name = std::move(field_name.value());
            field.scope = scope;

            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }

            Expected<std::int64_t> number = read_integer();
            if (!number) {
                return number.error();
            }
            if (!is_legal_field_number(number.value())) {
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
        return expect(detail::TokenType::RBRACE);
    }

    Expected<void> parse_message(std::vector<MessageSpec>* sink, const std::string& scope) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        if (spec_.total_messages >= IDL_MAX_MESSAGE_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        ++spec_.total_messages;

        MessageSpec message;
        message.name = std::move(name.value());
        message.scope = scope;
        message.syntax = spec_.syntax;

        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        const Expected<void> body = parse_message_body(message);
        if (!body) {
            return body.error();
        }
        sink->push_back(std::move(message));
        return make_ok();
    }

    Expected<void> parse_options(FieldSpec& field) {
        const Expected<void> opened = expect(detail::TokenType::LBRACKET);
        if (!opened) {
            return opened.error();
        }
        while (!at(detail::TokenType::RBRACKET)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            Expected<std::string> name = read_option_name();
            if (!name) {
                return name.error();
            }
            const Expected<void> equals = expect(detail::TokenType::EQUALS);
            if (!equals) {
                return equals.error();
            }
            if (name.value() == "packed") {
                Expected<bool> packed = read_bool_option_value();
                if (!packed) {
                    return packed.error();
                }
                field.packed = packed.value();
                field.has_packed = true;
            } else if (name.value() == "borrowed") {
                Expected<bool> borrowed = read_bool_option_value();
                if (!borrowed) {
                    return borrowed.error();
                }
                field.borrowed = borrowed.value();
                field.has_borrowed = true;
            } else if (name.value() == "default") {
                Expected<std::string> value =
                    consume_option_value(detail::TokenType::COMMA, detail::TokenType::RBRACKET);
                if (!value) {
                    return value.error();
                }
                field.has_default = true;
                field.default_value = std::move(value.value());
            } else {
                Expected<std::string> ignored =
                    consume_option_value(detail::TokenType::COMMA, detail::TokenType::RBRACKET);
                if (!ignored) {
                    return ignored.error();
                }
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
        Expected<std::string> value = read_type_name();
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
        if (!is_legal_field_number(number.value())) {
            return ErrorCode::IDL_INVALID_FIELD_NUMBER;
        }
        // The per message field cap is enforced here as well: a message of nothing but
        // map fields used to walk past it, because only the scalar branch checked it.
        if (message.fields.size() >= IDL_MAX_FIELD_COUNT_PER_MESSAGE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        FieldSpec field;
        field.is_map = true;
        field.name = std::move(field_name.value());
        field.scope = message.full_name();
        field.key_type = std::move(key.value());
        field.value_type = std::move(value.value());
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

            Expected<std::string> type = read_type_name();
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
            if (!is_legal_field_number(number.value())) {
                return ErrorCode::IDL_INVALID_FIELD_NUMBER;
            }
            const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
            if (!terminated) {
                return terminated.error();
            }

            FieldSpec member;
            member.type = std::move(type.value());
            member.name = std::move(field_name.value());
            member.scope = message.full_name();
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

    Expected<void> parse_enum(std::vector<EnumSpec>* sink, const std::string& scope) {
        const Expected<void> consumed = advance();
        if (!consumed) {
            return consumed.error();
        }
        Expected<std::string> name = read_identifier();
        if (!name) {
            return name.error();
        }
        if (spec_.total_enums >= IDL_MAX_ENUM_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        ++spec_.total_enums;

        EnumSpec enumeration;
        enumeration.name = std::move(name.value());
        enumeration.scope = scope;
        enumeration.syntax = spec_.syntax;

        const Expected<void> opened = expect(detail::TokenType::LBRACE);
        if (!opened) {
            return opened.error();
        }
        while (!at(detail::TokenType::RBRACE)) {
            if (at(detail::TokenType::END)) {
                return ErrorCode::IDL_SYNTAX_ERROR;
            }
            if (at_keyword("option")) {
                const Expected<void> parsed = parse_option_statement(&enumeration);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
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
        sink->push_back(std::move(enumeration));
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
            if (at_keyword("option")) {
                const Expected<void> parsed = parse_option_statement(nullptr);
                if (!parsed) {
                    return parsed.error();
                }
                continue;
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
            Expected<std::string> request = read_type_name();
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
            Expected<std::string> response = read_type_name();
            if (!response) {
                return response.error();
            }
            const Expected<void> close_response = expect(detail::TokenType::RPAREN);
            if (!close_response) {
                return close_response.error();
            }
            if (at(detail::TokenType::LBRACE)) {
                const Expected<void> open_body = advance();
                if (!open_body) {
                    return open_body.error();
                }
                while (!at(detail::TokenType::RBRACE)) {
                    if (at(detail::TokenType::END)) {
                        return ErrorCode::IDL_SYNTAX_ERROR;
                    }
                    if (!at_keyword("option")) {
                        return ErrorCode::IDL_SYNTAX_ERROR;
                    }
                    const Expected<void> parsed = parse_option_statement(nullptr);
                    if (!parsed) {
                        return parsed.error();
                    }
                }
                const Expected<void> close_body = expect(detail::TokenType::RBRACE);
                if (!close_body) {
                    return close_body.error();
                }
            } else {
                const Expected<void> terminated = expect(detail::TokenType::SEMICOLON);
                if (!terminated) {
                    return terminated.error();
                }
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

    static bool validate_default_value(const FieldDescriptor& field, std::string_view raw) {
        switch (field.type) {
            case FieldType::BOOL:
                return raw == "true" || raw == "false";
            case FieldType::STRING:
            case FieldType::BYTES:
                return raw.size() >= 2 && raw.front() == '"' && raw.back() == '"';
            case FieldType::ENUM: {
                if (field.enum_type == nullptr) {
                    return false;
                }
                for (std::size_t index = 0; index < field.enum_type->value_count; ++index) {
                    if (field.enum_type->values[index].name == raw) {
                        return true;
                    }
                }
                return false;
            }
            case FieldType::INT32:
            case FieldType::SINT32:
            case FieldType::SFIXED32:
            case FieldType::INT64:
            case FieldType::SINT64:
            case FieldType::SFIXED64: {
                const std::string text(raw);
                char* end = nullptr;
                errno = 0;
                const long long parsed = std::strtoll(text.c_str(), &end, 0);
                if (errno != 0 || end != text.c_str() + text.size()) {
                    return false;
                }
                if (field.type == FieldType::INT64 || field.type == FieldType::SINT64 ||
                    field.type == FieldType::SFIXED64) {
                    return true;
                }
                return parsed >= std::numeric_limits<std::int32_t>::min() &&
                       parsed <= std::numeric_limits<std::int32_t>::max();
            }
            case FieldType::UINT32:
            case FieldType::FIXED32:
            case FieldType::UINT64:
            case FieldType::FIXED64: {
                if (!raw.empty() && raw.front() == '-') {
                    return false;
                }
                const std::string text(raw);
                char* end = nullptr;
                errno = 0;
                const unsigned long long parsed = std::strtoull(text.c_str(), &end, 0);
                if (errno != 0 || end != text.c_str() + text.size()) {
                    return false;
                }
                if (field.type == FieldType::UINT64 || field.type == FieldType::FIXED64) {
                    return true;
                }
                return parsed <= std::numeric_limits<std::uint32_t>::max();
            }
            case FieldType::FLOAT:
            case FieldType::DOUBLE: {
                const std::string text(raw);
                char* end = nullptr;
                errno = 0;
                (void)std::strtod(text.c_str(), &end);
                return end == text.c_str() + text.size();
            }
            case FieldType::MESSAGE:
            case FieldType::MAP:
                return false;
        }
        return false;
    }

    Expected<void> build(Schema& schema) {
        schema.clear();
        schema.package_ = spec_.package;
        schema.syntax_ = spec_.syntax;

        // Flatten nested declarations into the descriptor arrays. Top-level declarations
        // keep their original order at the front; nested ones follow in declaration order.
        struct FlatMessage {
            const MessageSpec* spec = nullptr;
            std::string full_name;
        };
        struct FlatEnum {
            const EnumSpec* spec = nullptr;
            std::string full_name;
        };
        struct FlatExtend {
            const ExtendSpec* spec = nullptr;
            std::string scope;
            std::size_t file_id = 0;
        };
        std::vector<FlatMessage> flat_messages;
        std::vector<FlatEnum> flat_enums;
        std::vector<FlatExtend> flat_extends;

        flat_enums.reserve(spec_.enums.size());
        for (const EnumSpec& enumeration : spec_.enums) {
            flat_enums.push_back({&enumeration, enumeration.name});
        }
        flat_messages.reserve(spec_.messages.size());
        for (const MessageSpec& message : spec_.messages) {
            flat_messages.push_back({&message, message.name});
        }
        flat_extends.reserve(spec_.extends.size());
        for (const ExtendSpec& extension : spec_.extends) {
            flat_extends.push_back({&extension, std::string(), extension.file_id});
        }
        std::function<void(const MessageSpec&, const std::string&)> collect_nested =
            [&](const MessageSpec& message, const std::string& full_name) {
                flat_enums.reserve(flat_enums.size() + message.nested_enums.size());
                for (const EnumSpec& enumeration : message.nested_enums) {
                    flat_enums.push_back({&enumeration, full_name + "." + enumeration.name});
                }
                flat_extends.reserve(flat_extends.size() + message.extends.size());
                for (const ExtendSpec& extension : message.extends) {
                    flat_extends.push_back({&extension, full_name, extension.file_id});
                }
                flat_messages.reserve(flat_messages.size() + message.nested_messages.size());
                for (const MessageSpec& nested : message.nested_messages) {
                    const std::string nested_full = full_name + "." + nested.name;
                    flat_messages.push_back({&nested, nested_full});
                    collect_nested(nested, nested_full);
                }
            };
        for (const MessageSpec& message : spec_.messages) {
            collect_nested(message, message.name);
        }

        std::vector<FileSpec> fallback_files(1);
        const std::vector<FileSpec>& files = spec_.files.empty() ? fallback_files : spec_.files;
        const std::size_t file_count = files.size();
        std::vector<std::unordered_set<std::size_t>> public_closure(file_count);
        std::vector<bool> closure_ready(file_count, false);
        std::function<void(std::size_t)> compute_public_closure = [&](std::size_t file) {
            if (closure_ready[file]) {
                return;
            }
            closure_ready[file] = true;
            public_closure[file].insert(file);
            for (const auto& import : files[file].imports) {
                if (import.second != ImportKind::PUBLIC || import.first >= file_count) {
                    continue;
                }
                compute_public_closure(import.first);
                public_closure[file].insert(public_closure[import.first].begin(),
                                            public_closure[import.first].end());
            }
        };
        for (std::size_t file = 0; file < file_count; ++file) {
            compute_public_closure(file);
        }
        std::vector<std::unordered_set<std::size_t>> visible_files(file_count);
        for (std::size_t file = 0; file < file_count; ++file) {
            visible_files[file].insert(file);
            for (const auto& import : files[file].imports) {
                if (import.first >= file_count) {
                    continue;
                }
                compute_public_closure(import.first);
                visible_files[file].insert(public_closure[import.first].begin(),
                                           public_closure[import.first].end());
            }
        }
        auto is_visible = [&](std::size_t from_file, std::size_t symbol_file) {
            if (from_file >= visible_files.size()) {
                return true;
            }
            return visible_files[from_file].find(symbol_file) != visible_files[from_file].end();
        };

        // Messages, enums and services share one symbol namespace.
        std::unordered_set<std::string_view> symbols;
        for (const FlatMessage& message : flat_messages) {
            if (!symbols.insert(message.full_name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }
        for (const FlatEnum& enumeration : flat_enums) {
            if (!symbols.insert(enumeration.full_name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }
        for (const ServiceSpec& service : spec_.services) {
            if (!symbols.insert(service.name).second) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
        }

        for (std::size_t index = 0; index < flat_messages.size(); ++index) {
            const FlatMessage& message = flat_messages[index];
            if (schema.message_index_.find(message.full_name) != schema.message_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            MessageDescriptor descriptor;
            descriptor.name = schema.intern(message.full_name);
            descriptor.file_id = message.spec->file_id;
            schema.messages_.push_back(descriptor);
            schema.field_blocks_.emplace_back();
            schema.reserved_range_blocks_.emplace_back();
            schema.reserved_name_blocks_.emplace_back();
            schema.extension_range_blocks_.emplace_back();
            schema.extension_field_blocks_.emplace_back();
            schema.message_index_.emplace(schema.messages_.back().name, index);
            if (!schema.package_.empty()) {
                const std::string_view alias =
                    schema.intern(schema.package_ + "." + message.full_name);
                schema.message_index_.emplace(alias, index);
            }
        }

        for (std::size_t index = 0; index < flat_enums.size(); ++index) {
            const FlatEnum& enumeration = flat_enums[index];
            if (schema.enum_index_.find(enumeration.full_name) != schema.enum_index_.end()) {
                return ErrorCode::IDL_DUPLICATE_SYMBOL;
            }
            EnumDescriptor descriptor;
            descriptor.name = schema.intern(enumeration.full_name);
            descriptor.file_id = enumeration.spec->file_id;
            schema.enums_.push_back(descriptor);
            schema.enum_value_blocks_.emplace_back();
            schema.enum_reserved_range_blocks_.emplace_back();
            schema.enum_reserved_name_blocks_.emplace_back();
            schema.enum_index_.emplace(schema.enums_.back().name, index);
            if (!schema.package_.empty()) {
                const std::string_view alias =
                    schema.intern(schema.package_ + "." + enumeration.full_name);
                schema.enum_index_.emplace(alias, index);
            }
        }

        for (std::size_t index = 0; index < flat_enums.size(); ++index) {
            const EnumSpec& enumeration = *flat_enums[index].spec;
            std::vector<EnumValueDescriptor>& values = schema.enum_value_blocks_[index];
            values.reserve(enumeration.values.size());
            std::unordered_set<std::string_view> names;
            std::unordered_set<std::int32_t> numbers;
            for (const EnumValueSpec& value : enumeration.values) {
                const std::string_view name = schema.intern(value.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                if (!enumeration.allow_alias && !numbers.insert(value.number).second) {
                    return ErrorCode::IDL_DUPLICATE_ENUM_VALUE;
                }
                EnumValueDescriptor descriptor;
                descriptor.name = name;
                descriptor.number = value.number;
                values.push_back(descriptor);
            }
            if (enumeration.syntax == IdlSyntax::PROTO3 && !values.empty() &&
                values.front().number != 0) {
                return ErrorCode::IDL_INVALID_ENUM_VALUE;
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
            schema.enums_[index].allow_alias = enumeration.allow_alias;
        }

        // Resolves a type name in the protobuf scope rules: innermost message scope
        // outward, then package-qualified / absolute forms. Import visibility is checked
        // against the file that contains the reference.
        auto resolve_symbol = [&](const std::string& raw, const std::string& scope,
                                  std::size_t file_id, std::size_t& message_index,
                                  std::size_t& enum_index) -> bool {
            bool absolute = !raw.empty() && raw.front() == '.';
            std::string cleaned = absolute ? raw.substr(1) : raw;
            const std::string& package = schema.package_;
            auto strip_package = [&](const std::string& candidate) -> std::string {
                if (!package.empty() && candidate.size() > package.size() + 1 &&
                    candidate.compare(0, package.size(), package) == 0 &&
                    candidate[package.size()] == '.') {
                    return candidate.substr(package.size() + 1);
                }
                return candidate;
            };
            auto lookup = [&](const std::string& candidate) -> bool {
                const auto message_it = schema.message_index_.find(candidate);
                if (message_it != schema.message_index_.end()) {
                    if (!is_visible(file_id, schema.messages_[message_it->second].file_id)) {
                        return false;
                    }
                    message_index = message_it->second;
                    enum_index = static_cast<std::size_t>(-1);
                    return true;
                }
                const auto enum_it = schema.enum_index_.find(candidate);
                if (enum_it != schema.enum_index_.end()) {
                    if (!is_visible(file_id, schema.enums_[enum_it->second].file_id)) {
                        return false;
                    }
                    enum_index = enum_it->second;
                    message_index = static_cast<std::size_t>(-1);
                    return true;
                }
                return false;
            };
            if (absolute) {
                return lookup(strip_package(cleaned));
            }
            if (!package.empty() && cleaned.size() > package.size() + 1 &&
                cleaned.compare(0, package.size(), package) == 0 &&
                cleaned[package.size()] == '.') {
                return lookup(strip_package(cleaned));
            }
            std::string current = scope;
            while (true) {
                const std::string candidate = current.empty() ? cleaned : current + "." + cleaned;
                if (lookup(candidate)) {
                    return true;
                }
                if (current.empty()) {
                    break;
                }
                const std::size_t dot = current.find_last_of('.');
                if (dot == std::string::npos) {
                    current.clear();
                } else {
                    current.erase(dot);
                }
            }
            return false;
        };

        auto resolve_type = [&](const std::string& type_name, const std::string& scope,
                                std::size_t file_id,
                                FieldDescriptor& descriptor) -> Expected<void> {
            FieldType builtin = FieldType::BOOL;
            if (detail::builtin_field_type(type_name, builtin)) {
                descriptor.type = builtin;
                return make_ok();
            }
            std::size_t message_index = static_cast<std::size_t>(-1);
            std::size_t enum_index = static_cast<std::size_t>(-1);
            if (!resolve_symbol(type_name, scope, file_id, message_index, enum_index)) {
                return ErrorCode::IDL_UNKNOWN_TYPE;
            }
            if (message_index != static_cast<std::size_t>(-1)) {
                descriptor.type = FieldType::MESSAGE;
                descriptor.message_type = &schema.messages_[message_index];
                return make_ok();
            }
            descriptor.type = FieldType::ENUM;
            descriptor.enum_type = &schema.enums_[enum_index];
            return make_ok();
        };

        auto build_field = [&](const FieldSpec& field, IdlSyntax syntax, std::size_t file_id,
                               std::string_view owner_full_name,
                               FieldDescriptor& descriptor) -> Expected<void> {
            descriptor.name = schema.intern(field.name);
            descriptor.number = field.number;
            descriptor.label = field.label;
            descriptor.is_group = field.is_group;
            if (!field.oneof_name.empty()) {
                descriptor.oneof_name = schema.intern(field.oneof_name);
            }
            if (field.has_default) {
                descriptor.has_default = true;
                descriptor.default_value = schema.intern(field.default_value);
            }

            if (field.is_map) {
                FieldType key_builtin = FieldType::BOOL;
                if (!detail::builtin_field_type(field.key_type, key_builtin) ||
                    !is_map_key_type(key_builtin)) {
                    return ErrorCode::IDL_INVALID_MAP_KEY_TYPE;
                }

                FieldDescriptor value_descriptor;
                const Expected<void> value_resolved =
                    resolve_type(field.value_type, field.scope, file_id, value_descriptor);
                if (!value_resolved) {
                    return value_resolved.error();
                }

                std::vector<FieldDescriptor> entry_fields;
                FieldDescriptor key_field;
                key_field.name = schema.intern("key");
                key_field.number = 1;
                key_field.type = key_builtin;
                key_field.label = FieldLabel::OPTIONAL;
                key_field.explicit_presence = true;
                entry_fields.push_back(key_field);

                FieldDescriptor value_field;
                value_field.name = schema.intern("value");
                value_field.number = 2;
                value_field.type = value_descriptor.type;
                value_field.message_type = value_descriptor.message_type;
                value_field.enum_type = value_descriptor.enum_type;
                value_field.label = FieldLabel::OPTIONAL;
                value_field.explicit_presence = true;
                entry_fields.push_back(value_field);

                const std::string entry_name =
                    std::string(owner_full_name) + "_" + field.name + "_entry";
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
                descriptor.explicit_presence = true;
            } else {
                const Expected<void> resolved =
                    resolve_type(field.type, field.scope, file_id, descriptor);
                if (!resolved) {
                    return resolved.error();
                }
                if (!field.oneof_name.empty() && descriptor.type == FieldType::MAP) {
                    return ErrorCode::IDL_INVALID_ONEOF_MEMBER;
                }
                if (field.is_group && descriptor.type != FieldType::MESSAGE) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                descriptor.explicit_presence = true;
                if (syntax == IdlSyntax::PROTO3 && field.implicit &&
                    descriptor.type != FieldType::MESSAGE) {
                    descriptor.explicit_presence = false;
                }
            }

            if (field.has_packed) {
                if (field.packed &&
                    !(descriptor.label == FieldLabel::REPEATED && is_packable(descriptor.type))) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                descriptor.packed = field.packed;
            } else {
                descriptor.packed = syntax == IdlSyntax::PROTO3 &&
                                    descriptor.label == FieldLabel::REPEATED &&
                                    is_packable(descriptor.type);
            }

            if (field.has_borrowed && field.borrowed) {
                // Only a singular string / bytes field can hand its bytes to the caller as a
                // view. A repeated field would need a vector of views whose storage outlives
                // the call, and a scalar has nothing to borrow.
                if (descriptor.type != FieldType::STRING && descriptor.type != FieldType::BYTES) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                if (descriptor.label == FieldLabel::REPEATED) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                // A declared default would have to live somewhere beyond the borrowed bytes.
                if (field.has_default) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
                descriptor.borrowed = true;
            }

            if (field.has_default) {
                if (syntax != IdlSyntax::PROTO2 || descriptor.label == FieldLabel::REPEATED ||
                    descriptor.type == FieldType::MESSAGE || descriptor.type == FieldType::MAP ||
                    !validate_default_value(descriptor, descriptor.default_value)) {
                    return ErrorCode::IDL_SYNTAX_ERROR;
                }
            }
            if (!field.oneof_name.empty() && descriptor.label != FieldLabel::OPTIONAL) {
                return ErrorCode::IDL_INVALID_ONEOF_MEMBER;
            }
            return make_ok();
        };

        for (std::size_t index = 0; index < flat_messages.size(); ++index) {
            const MessageSpec& message = *flat_messages[index].spec;
            const std::string& full_name = flat_messages[index].full_name;
            std::vector<FieldDescriptor>& block = schema.field_blocks_[index];
            block.reserve(message.fields.size());
            std::unordered_set<std::uint32_t> numbers;
            std::unordered_set<std::string_view> names;

            for (const FieldSpec& field : message.fields) {
                FieldDescriptor descriptor;
                const Expected<void> built =
                    build_field(field, message.syntax, message.file_id, full_name, descriptor);
                if (!built) {
                    return built.error();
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

            std::vector<ExtensionRange>& extension_ranges = schema.extension_range_blocks_[index];
            extension_ranges.reserve(message.extension_ranges.size());
            for (const ReservedRangeSpec& range : message.extension_ranges) {
                if (range.last < range.first || range.first < 1 ||
                    range.last > static_cast<std::int64_t>(MESSAGE_MAX_FIELD_NUMBER)) {
                    return ErrorCode::IDL_INVALID_FIELD_NUMBER;
                }
                if (message.is_reserved_number(static_cast<std::uint32_t>(range.first)) ||
                    message.is_reserved_number(static_cast<std::uint32_t>(range.last))) {
                    return ErrorCode::IDL_RESERVED_CONFLICT;
                }
                ExtensionRange entry;
                entry.first = static_cast<std::uint32_t>(range.first);
                entry.last = static_cast<std::uint32_t>(range.last);
                extension_ranges.push_back(entry);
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
            schema.messages_[index].extension_ranges = extension_ranges.data();
            schema.messages_[index].extension_range_count = extension_ranges.size();
            schema.messages_[index].fields = block.data();
            schema.messages_[index].field_count = block.size();
            schema.messages_[index].oneofs = schema.oneof_descriptor_blocks_[index].data();
            schema.messages_[index].oneof_count = schema.oneof_descriptor_blocks_[index].size();
        }

        // Extension fields live on their target message descriptor, after the ordinary
        // fields have settled. Their declarations resolve types in the scope of the
        // `extend` block and in the file that contains it.
        for (const FlatExtend& extension : flat_extends) {
            const ExtendSpec& ext = *extension.spec;
            std::size_t target_message = static_cast<std::size_t>(-1);
            std::size_t target_enum = static_cast<std::size_t>(-1);
            if (!resolve_symbol(ext.target, extension.scope, extension.file_id, target_message,
                                target_enum) ||
                target_message == static_cast<std::size_t>(-1)) {
                return ErrorCode::IDL_UNKNOWN_TYPE;
            }
            MessageDescriptor& target = schema.messages_[target_message];
            std::vector<FieldDescriptor>& block = schema.extension_field_blocks_[target_message];
            for (const FieldSpec& field : ext.fields) {
                FieldDescriptor descriptor;
                const Expected<void> built = build_field(
                    field, IdlSyntax::PROTO2, extension.file_id, extension.scope, descriptor);
                if (!built) {
                    return built.error();
                }
                descriptor.is_extension = true;
                if (!target.has_extension_number(descriptor.number) ||
                    target.is_reserved_number(descriptor.number) ||
                    target.is_reserved_name(descriptor.name)) {
                    return ErrorCode::IDL_INVALID_FIELD_NUMBER;
                }
                for (std::size_t index = 0; index < target.field_count; ++index) {
                    if (target.fields[index].number == descriptor.number ||
                        target.fields[index].name == descriptor.name) {
                        return ErrorCode::IDL_DUPLICATE_FIELD;
                    }
                }
                for (const FieldDescriptor& known : block) {
                    if (known.number == descriptor.number || known.name == descriptor.name) {
                        return ErrorCode::IDL_DUPLICATE_FIELD;
                    }
                }
                block.push_back(descriptor);
            }
        }
        for (std::size_t index = 0; index < schema.messages_.size(); ++index) {
            const std::vector<FieldDescriptor>& block = schema.extension_field_blocks_[index];
            schema.messages_[index].extensions = block.data();
            schema.messages_[index].extension_count = block.size();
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
            if (!schema.package_.empty()) {
                const std::string_view alias = schema.intern(schema.package_ + "." + service.name);
                schema.service_index_.emplace(alias, index);
            }
        }

        for (std::size_t index = 0; index < spec_.services.size(); ++index) {
            const ServiceSpec& service = spec_.services[index];
            std::vector<MethodDescriptor>& methods = schema.method_blocks_[index];
            methods.reserve(service.methods.size());
            std::unordered_set<std::string_view> names;

            for (const MethodSpec& method : service.methods) {
                std::size_t request_message = static_cast<std::size_t>(-1);
                std::size_t request_enum = static_cast<std::size_t>(-1);
                std::size_t response_message = static_cast<std::size_t>(-1);
                std::size_t response_enum = static_cast<std::size_t>(-1);
                if (!resolve_symbol(method.request, std::string(), service.file_id, request_message,
                                    request_enum) ||
                    request_message == static_cast<std::size_t>(-1) ||
                    !resolve_symbol(method.response, std::string(), service.file_id,
                                    response_message, response_enum) ||
                    response_message == static_cast<std::size_t>(-1)) {
                    return ErrorCode::IDL_UNKNOWN_TYPE;
                }
                const std::string_view name = schema.intern(method.name);
                if (!names.insert(name).second) {
                    return ErrorCode::IDL_DUPLICATE_SYMBOL;
                }
                MethodDescriptor descriptor;
                descriptor.name = name;
                descriptor.request = &schema.messages_[request_message];
                descriptor.response = &schema.messages_[response_message];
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
        // Resolved paths already merged, mapped to their document id: a diamond import
        // is read once.
        std::unordered_map<std::string, std::size_t> loaded;
        std::size_t documents = 0;
    };

    static void assign_file_id(MessageSpec& message, std::size_t file_id) {
        message.file_id = file_id;
        for (EnumSpec& enumeration : message.nested_enums) {
            enumeration.file_id = file_id;
        }
        for (ExtendSpec& extension : message.extends) {
            extension.file_id = file_id;
        }
        for (MessageSpec& nested : message.nested_messages) {
            assign_file_id(nested, file_id);
        }
    }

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

        const std::size_t file_id = state.merged.files.size();
        state.merged.files.emplace_back();
        state.on_stack.insert(key);
        // Imports run before the document merges, which is what puts a dependency ahead of
        // the file that needs it.
        for (const ImportSpec& request : parser.spec_.imports) {
            if (!loader) {
                if (request.kind == ImportKind::WEAK) {
                    continue;
                }
                // A document with imports needs a loader: without one the import is an
                // error rather than a silent hole in the schema.
                return ErrorCode::IDL_IMPORT_FAILED;
            }
            std::string resolved;
            Expected<std::string> text = loader(request.path, origin, resolved);
            if (!text) {
                if (request.kind == ImportKind::WEAK) {
                    continue;
                }
                return text.error();
            }
            const Expected<void> nested = load(text.value(), resolved, loader, state, depth + 1);
            if (!nested) {
                return nested.error();
            }
            const auto target = state.loaded.find(resolved);
            if (target != state.loaded.end()) {
                state.merged.files[file_id].imports.emplace_back(target->second, request.kind);
            }
        }
        state.on_stack.erase(key);

        if (depth == 0) {
            state.merged.syntax = parser.spec_.syntax;
            state.merged.has_syntax = parser.spec_.has_syntax;
        }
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
            assign_file_id(message, file_id);
            state.merged.messages.push_back(std::move(message));
        }
        for (EnumSpec& enumeration : parser.spec_.enums) {
            if (state.merged.enums.size() >= IDL_MAX_ENUM_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            enumeration.file_id = file_id;
            state.merged.enums.push_back(std::move(enumeration));
        }
        for (ServiceSpec& service : parser.spec_.services) {
            if (state.merged.services.size() >= IDL_MAX_SERVICE_COUNT) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            service.file_id = file_id;
            state.merged.services.push_back(std::move(service));
        }
        for (ExtendSpec& extension : parser.spec_.extends) {
            extension.file_id = file_id;
            state.merged.extends.push_back(std::move(extension));
        }
        state.loaded.emplace(key, file_id);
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

// This file is a body, not a header with a body: in the header-only build the macro
// makes every definition inline, and in the compiled build exactly one translation
// unit (src/idl/parser.cpp) includes it.
// NOLINTBEGIN(misc-definitions-in-headers)

// Parses one IDL document into schema. An `import` directive has nowhere to resolve without
// a loader, so a document that carries one fails with IDL_IMPORT_FAILED here; the overload
// below, or `parse_idl_file` in `tinyrpc/idl/loader.hpp`, reads a tree of files.
TINYRPC_CORE_INLINE Expected<void> parse_idl(std::string_view source, Schema& schema) {
    return Parser::parse_document(source, std::string_view("inline.idl"), ImportLoader{}, schema);
}

// Parses `source` and everything it imports. `origin` names this document for the cycle check
// and is what the loader sees as the importing path.
TINYRPC_CORE_INLINE Expected<void> parse_idl(std::string_view source, std::string_view origin,
                                             const ImportLoader& loader, Schema& schema) {
    return Parser::parse_document(source, origin, loader, schema);
}
// NOLINTEND(misc-definitions-in-headers)

}  // namespace tinyrpc::idl

#endif  // TINYRPC_DETAIL_IDL_PARSER_IMPL_HPP
