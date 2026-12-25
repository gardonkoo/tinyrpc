#ifndef TINYRPC_IDL_GENERATOR_HPP
#define TINYRPC_IDL_GENERATOR_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/field_type.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace tinyrpc::idl::internal {

// Options for the C++ header generator.
struct GeneratorOptions {
    // Namespace that wraps the generated declarations, e.g. "demo::echo".
    std::string namespace_name;
    // Include guard; required so two generated headers can coexist.
    std::string header_guard;
    // Source file name, only used in the banner comment.
    std::string source_name;
    // Header generated for the message types; service headers include it.
    std::string include_name;
};

// Which side of a service a generated header belongs to.
enum class ServiceRole { Client, Server };

namespace detail {

inline const char* cpp_scalar_type(FieldType type) noexcept {
    switch (type) {
        case FieldType::BOOL:
            return "bool";
        case FieldType::INT32:
        case FieldType::SINT32:
        case FieldType::SFIXED32:
            return "std::int32_t";
        case FieldType::INT64:
        case FieldType::SINT64:
        case FieldType::SFIXED64:
            return "std::int64_t";
        case FieldType::UINT32:
        case FieldType::FIXED32:
            return "std::uint32_t";
        case FieldType::UINT64:
        case FieldType::FIXED64:
            return "std::uint64_t";
        case FieldType::FLOAT:
            return "float";
        case FieldType::DOUBLE:
            return "double";
        case FieldType::STRING:
        case FieldType::BYTES:
            return "std::string";
        case FieldType::ENUM:
        case FieldType::MESSAGE:
        case FieldType::MAP:
            break;
    }
    return "void";
}

// Generated C++ identifiers replace the dots of nested protobuf scopes with
// underscores: `Outer.Inner` becomes `Outer_Inner`. The dotted name stays in
// `kIdlName`, where descriptor lookup expects it.
inline std::string cpp_type_name(std::string_view idl_name) {
    std::string result;
    result.reserve(idl_name.size());
    for (const char character : idl_name) {
        result.push_back(character == '.' ? '_' : character);
    }
    return result;
}

inline std::string cpp_inner_type(FieldType type, const EnumDescriptor* enum_type,
                                  const MessageDescriptor* message_type) {
    if (type == FieldType::ENUM) {
        return enum_type != nullptr ? cpp_type_name(enum_type->name) : "std::int32_t";
    }
    if (type == FieldType::MESSAGE) {
        return message_type != nullptr ? cpp_type_name(message_type->name) : "void";
    }
    return cpp_scalar_type(type);
}

inline std::string cpp_map_value_type(const FieldDescriptor& field) {
    const MessageDescriptor* entry = field.message_type;
    std::string value_inner = "std::int32_t";
    if (entry != nullptr) {
        const FieldDescriptor* value_desc = entry->find_field(2);
        if (value_desc != nullptr) {
            value_inner =
                cpp_inner_type(value_desc->type, value_desc->enum_type, value_desc->message_type);
        }
    }
    return std::string("std::map<") + cpp_scalar_type(field.key_type) + ", " + value_inner + ">";
}

// A field annotated `[borrowed = true]` is decoded as a view into the request bytes, so the
// generated member is a std::string_view: keeping one past the call reads as what it is, a
// reference to memory the service does not own.
inline bool is_borrowed_string(const FieldDescriptor& field) noexcept {
    return field.borrowed && (field.type == FieldType::STRING || field.type == FieldType::BYTES) &&
           field.label != FieldLabel::REPEATED;
}

inline std::string cpp_value_type(const FieldDescriptor& field) {
    if (field.type == FieldType::MAP) {
        return cpp_map_value_type(field);
    }
    std::string inner = cpp_inner_type(field.type, field.enum_type, field.message_type);
    if (is_borrowed_string(field)) {
        inner = "std::string_view";
    }
    switch (field.label) {
        case FieldLabel::OPTIONAL:
            if (!field.explicit_presence) {
                return inner;
            }
            return "std::optional<" + inner + ">";
        case FieldLabel::REQUIRED:
            return inner;
        case FieldLabel::REPEATED:
            return "std::vector<" + inner + ">";
    }
    return inner;
}

// Default value written into the struct for a proto3 implicit-presence member.
inline std::string cpp_zero_value(const FieldDescriptor& field) {
    switch (field.type) {
        case FieldType::BOOL:
            return "false";
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
            return "0";
        case FieldType::STRING:
        case FieldType::BYTES:
            return "{}";
        case FieldType::ENUM:
            if (field.enum_type != nullptr) {
                return "static_cast<" + cpp_type_name(field.enum_type->name) + ">(0)";
            }
            return "static_cast<std::int32_t>(0)";
        case FieldType::MESSAGE:
        case FieldType::MAP:
            return "{}";
    }
    return "{}";
}

// C++ expression for a proto2 `[default = ...]` raw value.
inline std::string cpp_declared_default(const FieldDescriptor& field) {
    std::string raw(field.default_value);
    if (field.type == FieldType::ENUM) {
        if (field.enum_type != nullptr) {
            return cpp_type_name(field.enum_type->name) + "::" + raw;
        }
        return "static_cast<std::int32_t>(0)";
    }
    if (field.type == FieldType::STRING || field.type == FieldType::BYTES) {
        return raw.empty() ? "std::string{}" : raw;
    }
    if (field.type == FieldType::FLOAT) {
        if (raw == "inf") {
            return "std::numeric_limits<float>::infinity()";
        }
        if (raw == "-inf") {
            return "-std::numeric_limits<float>::infinity()";
        }
        if (raw == "nan") {
            return "std::numeric_limits<float>::quiet_NaN()";
        }
        std::string literal = raw.empty() ? "0.0F" : raw;
        if (literal.find('.') == std::string::npos && literal.find('e') == std::string::npos &&
            literal.find('E') == std::string::npos) {
            literal += ".0";
        }
        return literal + "F";
    }
    if (field.type == FieldType::DOUBLE) {
        if (raw == "inf") {
            return "std::numeric_limits<double>::infinity()";
        }
        if (raw == "-inf") {
            return "-std::numeric_limits<double>::infinity()";
        }
        if (raw == "nan") {
            return "std::numeric_limits<double>::quiet_NaN()";
        }
        std::string literal = raw.empty() ? "0.0" : raw;
        if (literal.find('.') == std::string::npos && literal.find('e') == std::string::npos &&
            literal.find('E') == std::string::npos) {
            literal += ".0";
        }
        return literal;
    }
    if (field.type == FieldType::BOOL) {
        return raw == "true" ? "true" : "false";
    }
    if (!raw.empty() && (raw.back() == 'u' || raw.back() == 'U')) {
        return raw;
    }
    if (field.type == FieldType::UINT32 || field.type == FieldType::FIXED32) {
        return raw + "U";
    }
    if (field.type == FieldType::UINT64 || field.type == FieldType::FIXED64) {
        return raw + "ULL";
    }
    if (field.type == FieldType::INT64 || field.type == FieldType::SINT64 ||
        field.type == FieldType::SFIXED64) {
        return raw + "LL";
    }
    return raw.empty() ? "0" : raw;
}

inline const char* field_setter(FieldType type) noexcept {
    switch (type) {
        case FieldType::BOOL:
            return "set_bool";
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::ENUM:
            return "set_int64";
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
            return "set_uint64";
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
            return "set_double";
        case FieldType::STRING:
            return "set_string";
        case FieldType::BYTES:
            return "set_bytes";
        case FieldType::MESSAGE:
        case FieldType::MAP:
            break;
    }
    return "set_int64";
}

// Expression that converts a C++ field value into the setter argument.
inline std::string setter_argument(FieldType type, std::string_view expression) {
    std::string source(expression);
    switch (type) {
        case FieldType::BOOL:
        case FieldType::STRING:
        case FieldType::BYTES:
            return source;
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::ENUM:
            return "static_cast<std::int64_t>(" + source + ")";
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
            return "static_cast<std::uint64_t>(" + source + ")";
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
            return "static_cast<double>(" + source + ")";
        case FieldType::MESSAGE:
        case FieldType::MAP:
            break;
    }
    return source;
}

// Expression that reads a scalar field value from `source`, a FieldValue
// expression. Enum fields are handled separately because they need a cast.
inline std::string reader_expression(FieldType type, std::string_view source) {
    std::string value(source);
    switch (type) {
        case FieldType::BOOL:
            return value + ".as_bool()";
        case FieldType::INT32:
            return "static_cast<std::int32_t>(" + value + ".as_int64())";
        case FieldType::INT64:
            return value + ".as_int64()";
        case FieldType::SINT32:
            return "static_cast<std::int32_t>(" + value + ".as_int64())";
        case FieldType::SINT64:
        case FieldType::SFIXED64:
            return value + ".as_int64()";
        case FieldType::SFIXED32:
            return "static_cast<std::int32_t>(" + value + ".as_int64())";
        case FieldType::UINT32:
        case FieldType::FIXED32:
            return "static_cast<std::uint32_t>(" + value + ".as_uint64())";
        case FieldType::UINT64:
        case FieldType::FIXED64:
            return value + ".as_uint64()";
        case FieldType::FLOAT:
            return "static_cast<float>(" + value + ".as_double())";
        case FieldType::DOUBLE:
            return value + ".as_double()";
        case FieldType::STRING:
        case FieldType::BYTES:
            return value + ".as_string()";
        case FieldType::ENUM:
        case FieldType::MESSAGE:
        case FieldType::MAP:
            break;
    }
    return value + ".as_int64()";
}

// Field numbers of the other members of this field's oneof group, if any.
inline std::vector<std::uint32_t> oneof_siblings(const MessageDescriptor& message,
                                                 const FieldDescriptor& field) {
    std::vector<std::uint32_t> result;
    if (field.oneof_name.empty()) {
        return result;
    }
    const OneofDescriptor* oneof = message.find_oneof(field.oneof_name);
    if (oneof == nullptr) {
        return result;
    }
    for (std::size_t index = 0; index < oneof->member_count; ++index) {
        if (oneof->members[index] != field.number) {
            result.push_back(oneof->members[index]);
        }
    }
    return result;
}

// Reads a scalar / enum field from a FieldValue expression, applying the enum
// cast when needed.
inline std::string typed_reader(const FieldDescriptor& desc, std::string_view source) {
    if (desc.type == FieldType::ENUM) {
        return "static_cast<" +
               (desc.enum_type != nullptr ? cpp_type_name(desc.enum_type->name)
                                          : std::string("std::int32_t")) +
               ">(" + std::string(source) + ".as_int64())";
    }
    return reader_expression(desc.type, source);
}

// Emits messages in dependency order so a struct can hold nested messages by
// value. Cyclic message graphs are rejected.
// Every MESSAGE field, and the value of every map, has to name a descriptor before the emitters
// can spell its type out. The parser guarantees it - resolve_type answers IDL_UNKNOWN_TYPE first -
// but a Schema assembled or mutated by hand can carry such a field, and the emitters would spell
// out `nullptr->name`. One pass up front turns that into an error code.
inline Expected<void> validate_message_types(const MessageDescriptor& message) {
    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        if (field.type == FieldType::MESSAGE && field.message_type == nullptr) {
            return ErrorCode::IDL_UNKNOWN_TYPE;
        }
        if (field.type != FieldType::MAP) {
            continue;
        }
        const MessageDescriptor* entry = field.message_type;
        if (entry == nullptr) {
            return ErrorCode::IDL_UNKNOWN_TYPE;
        }
        const FieldDescriptor* key_desc = entry->find_field(1);
        const FieldDescriptor* value_desc = entry->find_field(2);
        if (key_desc == nullptr || value_desc == nullptr) {
            return ErrorCode::IDL_UNKNOWN_TYPE;
        }
        if (value_desc->type == FieldType::MESSAGE && value_desc->message_type == nullptr) {
            return ErrorCode::IDL_UNKNOWN_TYPE;
        }
    }
    return make_ok();
}

inline Expected<void> validate_message_types(const Schema& schema) {
    for (std::size_t index = 0; index < schema.message_count(); ++index) {
        const MessageDescriptor* message = schema.message_at(index);
        if (message == nullptr) {
            return ErrorCode::IDL_UNKNOWN_TYPE;
        }
        const Expected<void> checked = validate_message_types(*message);
        if (!checked) {
            return checked;
        }
    }
    return make_ok();
}

inline Expected<void> order_messages(const Schema& schema,
                                     std::vector<const MessageDescriptor*>& ordered) {
    std::unordered_map<std::string_view, const MessageDescriptor*> by_name;
    for (std::size_t index = 0; index < schema.message_count(); ++index) {
        const MessageDescriptor* message = schema.message_at(index);
        by_name.emplace(message->name, message);
    }

    std::unordered_map<const MessageDescriptor*, std::uint8_t> marks;
    std::function<Expected<void>(const MessageDescriptor*)> visit =
        [&](const MessageDescriptor* message) -> Expected<void> {
        std::uint8_t& mark = marks[message];
        if (mark == 2) {
            return make_ok();
        }
        if (mark == 1) {
            return ErrorCode::IDL_CYCLIC_MESSAGE;
        }
        mark = 1;
        for (std::size_t index = 0; index < message->field_count; ++index) {
            const FieldDescriptor& field = message->fields[index];
            const MessageDescriptor* nested = nullptr;
            if (field.type == FieldType::MESSAGE) {
                nested = field.message_type;
            } else if (field.type == FieldType::MAP && field.message_type != nullptr) {
                const FieldDescriptor* value_desc = field.message_type->find_field(2);
                if (value_desc != nullptr && value_desc->type == FieldType::MESSAGE) {
                    nested = value_desc->message_type;
                }
            }
            if (nested == nullptr) {
                continue;
            }
            const auto it = by_name.find(nested->name);
            if (it == by_name.end()) {
                return ErrorCode::IDL_UNKNOWN_TYPE;
            }
            const Expected<void> result = visit(it->second);
            if (!result) {
                return result.error();
            }
        }
        mark = 2;
        ordered.push_back(message);
        return make_ok();
    };

    for (std::size_t index = 0; index < schema.message_count(); ++index) {
        const Expected<void> result = visit(schema.message_at(index));
        if (!result) {
            return result.error();
        }
    }
    return make_ok();
}

inline void append_line(std::string& out, std::string_view line) {
    out.append(line);
    out.push_back('\n');
}

inline void emit_enum(std::string& out, const EnumDescriptor& enumeration) {
    out += "enum class " + cpp_type_name(enumeration.name) + " : std::int32_t {\n";
    for (std::size_t index = 0; index < enumeration.value_count; ++index) {
        const EnumValueDescriptor& value = enumeration.values[index];
        out += "    " + std::string(value.name) + " = " + std::to_string(value.number) + ",\n";
    }
    append_line(out, "};");
    out.push_back('\n');
}

inline void emit_struct(std::string& out, const MessageDescriptor& message) {
    const std::string idl_name(message.name);
    const std::string name = cpp_type_name(message.name);
    out += "struct " + name + " {\n";
    out += "    static constexpr const char* kIdlName = \"" + idl_name + "\";\n";
    out.push_back('\n');
    if (message.field_count == 0) {
        append_line(out, "    // No fields.");
    }
    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        out += "    " + cpp_value_type(field) + " " + std::string(field.name);
        if (field.label == FieldLabel::OPTIONAL && !field.explicit_presence) {
            out += " = " + cpp_zero_value(field);
        }
        out += ";  // " + std::to_string(field.number) + "\n";
    }
    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        if (!field.has_default || field.label != FieldLabel::OPTIONAL ||
            field.type == FieldType::MESSAGE || field.type == FieldType::MAP) {
            continue;
        }
        const std::string inner = cpp_inner_type(field.type, field.enum_type, field.message_type);
        out += "    " + inner + " " + std::string(field.name) + "_or_default() const {\n";
        out += "        return " + std::string(field.name) + ".value_or(" +
               cpp_declared_default(field) + ");\n";
        append_line(out, "    }");
    }
    out.push_back('\n');
    out += "    static const tinyrpc::idl::MessageDescriptor* descriptor(\n";
    out += "        const tinyrpc::idl::Schema& schema) noexcept;\n";
    append_line(out, "};");
    out.push_back('\n');
}

inline void emit_to_message(std::string& out, const MessageDescriptor& message) {
    const std::string name = cpp_type_name(message.name);
    out += "inline void to_message(const " + name + "& value, tinyrpc::idl::DynamicMessage& out,\n";
    out += "                       const tinyrpc::idl::Schema& schema) {\n";
    append_line(out, "    (void)schema;");
    append_line(out, "    out.clear();");
    if (message.field_count == 0) {
        append_line(out, "    (void)value;");
    }

    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        const std::string number = std::to_string(field.number);
        const std::string member = "value." + std::string(field.name);

        if (field.type == FieldType::MAP) {
            const MessageDescriptor* entry = field.message_type;
            const FieldDescriptor* key_desc = entry != nullptr ? entry->find_field(1) : nullptr;
            const FieldDescriptor* value_desc = entry != nullptr ? entry->find_field(2) : nullptr;
            out += "    for (const auto& map_entry : " + member + ") {\n";
            out += "        const tinyrpc::idl::MessageDescriptor* entry_desc = " + name +
                   "::descriptor(schema)->find_field(" + number + ")->message_type;\n";
            out += "        tinyrpc::idl::DynamicMessage entry(entry_desc);\n";
            if (key_desc != nullptr) {
                out += "        entry.mutable_field(1)->" +
                       std::string(field_setter(key_desc->type)) + "(" +
                       setter_argument(key_desc->type, "map_entry.first") + ");\n";
            }
            if (value_desc != nullptr) {
                if (value_desc->type == FieldType::MESSAGE) {
                    out +=
                        "        tinyrpc::idl::DynamicMessage& entry_nested = "
                        "entry.mutable_field(2)->mutable_message(" +
                        cpp_type_name(value_desc->message_type->name) + "::descriptor(schema));\n";
                    out += "        to_message(map_entry.second, entry_nested, schema);\n";
                } else {
                    out += "        entry.mutable_field(2)->" +
                           std::string(field_setter(value_desc->type)) + "(" +
                           setter_argument(value_desc->type, "map_entry.second") + ");\n";
                }
            }
            out += "        out.mutable_field(" + number +
                   ")->add_element().set_message(std::make_unique<tinyrpc::idl::DynamicMessage>("
                   "std::move(entry)));\n";
            out += "    }\n";
            continue;
        }

        if (field.type == FieldType::MESSAGE) {
            const std::string nested = cpp_type_name(field.message_type->name);
            switch (field.label) {
                case FieldLabel::REQUIRED:
                    out += "    to_message(" + member + ", out.mutable_field(" + number +
                           ")->mutable_message(" + nested + "::descriptor(schema)), schema);\n";
                    break;
                case FieldLabel::OPTIONAL:
                    out += "    if (" + member + ".has_value()) {\n";
                    out += "        to_message(*" + member + ", out.mutable_field(" + number +
                           ")->mutable_message(" + nested + "::descriptor(schema)), schema);\n";
                    append_line(out, "    }");
                    break;
                case FieldLabel::REPEATED:
                    out += "    for (const auto& element : " + member + ") {\n";
                    out += "        to_message(element, out.mutable_field(" + number +
                           ")->add_element().mutable_message(" + nested +
                           "::descriptor(schema)), schema);\n";
                    append_line(out, "    }");
                    break;
            }
            continue;
        }

        const std::string setter =
            is_borrowed_string(field) ? "set_borrowed_string" : field_setter(field.type);
        switch (field.label) {
            case FieldLabel::REQUIRED:
                out += "    out.mutable_field(" + number + ")->" + setter + "(" +
                       setter_argument(field.type, member) + ");\n";
                break;
            case FieldLabel::OPTIONAL: {
                if (!field.explicit_presence) {
                    out += "    out.mutable_field(" + number + ")->" + setter + "(" +
                           setter_argument(field.type, member) + ");\n";
                    break;
                }
                const std::vector<std::uint32_t> siblings = oneof_siblings(message, field);
                out += "    if (" + member + ".has_value()) {\n";
                for (const std::uint32_t sibling : siblings) {
                    out += "        out.mutable_field(" + std::to_string(sibling) + ")->clear();\n";
                }
                out += "        out.mutable_field(" + number + ")->" + setter + "(" +
                       setter_argument(field.type, "*" + member) + ");\n";
                append_line(out, "    }");
                break;
            }
            case FieldLabel::REPEATED:
                out += "    for (const auto& element : " + member + ") {\n";
                out += "        out.mutable_field(" + number + ")->add_element()." + setter + "(" +
                       setter_argument(field.type, "element") + ");\n";
                append_line(out, "    }");
                break;
        }
    }
    append_line(out, "}");
    out.push_back('\n');
}

inline void emit_from_message(std::string& out, const MessageDescriptor& message) {
    const std::string name = cpp_type_name(message.name);
    out += "inline tinyrpc::Expected<void> from_message(const tinyrpc::idl::DynamicMessage& in,\n";
    out += "                                            " + name + "& value,\n";
    out += "                                            const tinyrpc::idl::Schema& schema) {\n";
    append_line(out, "    (void)schema;");
    if (message.field_count == 0) {
        append_line(out, "    (void)in;");
        append_line(out, "    (void)value;");
    }

    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        const std::string number = std::to_string(field.number);
        const std::string member = "value." + std::string(field.name);

        append_line(out, "    {");
        append_line(
            out, "        const tinyrpc::idl::FieldValue* field = in.find_field(" + number + ");");

        if (field.type == FieldType::MAP) {
            const MessageDescriptor* entry = field.message_type;
            const FieldDescriptor* key_desc = entry != nullptr ? entry->find_field(1) : nullptr;
            const FieldDescriptor* value_desc = entry != nullptr ? entry->find_field(2) : nullptr;
            out += "        if (field != nullptr) {\n";
            out += "            " + member + ".clear();\n";
            out +=
                "            for (std::size_t index = 0; index < field->element_count(); ++index) "
                "{\n";
            out +=
                "                const tinyrpc::idl::FieldValue& entry = field->element(index);\n";
            out += "                if (entry.message() == nullptr) {\n";
            out += "                    return tinyrpc::ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;\n";
            out += "                }\n";
            out +=
                "                const tinyrpc::idl::FieldValue* entry_key = "
                "entry.message()->find_field(1);\n";
            out +=
                "                const tinyrpc::idl::FieldValue* entry_value = "
                "entry.message()->find_field(2);\n";
            out += "                if (entry_key == nullptr || entry_value == nullptr) {\n";
            out += "                    return tinyrpc::ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;\n";
            out += "                }\n";
            if (key_desc != nullptr) {
                const std::string key_expr = typed_reader(*key_desc, "(*entry_key)");
                if (value_desc != nullptr && value_desc->type == FieldType::MESSAGE) {
                    const std::string nested_type = cpp_type_name(value_desc->message_type->name);
                    // An entry may carry a key and no value, which protobuf reads as the value
                    // type's default: the nested message stays default-constructed instead of
                    // the null field being dereferenced.
                    out += "                " + nested_type + " entry_nested;\n";
                    out += "                if (entry_value->message() != nullptr) {\n";
                    out +=
                        "                    const tinyrpc::Expected<void> converted = "
                        "from_message(*entry_value->message(), entry_nested, schema);\n";
                    out += "                    if (!converted) {\n";
                    out += "                        return converted.error();\n";
                    out += "                    }\n";
                    out += "                }\n";
                    out += "                " + member + "[" + key_expr +
                           "] = std::move(entry_nested);\n";
                } else if (value_desc != nullptr) {
                    const std::string value_expr = typed_reader(*value_desc, "(*entry_value)");
                    out +=
                        "                " + member + "[" + key_expr + "] = " + value_expr + ";\n";
                }
            }
            out += "            }\n";
            out += "        }\n";
            append_line(out, "    }");
            continue;
        }

        if (field.type == FieldType::MESSAGE) {
            switch (field.label) {
                case FieldLabel::REQUIRED:
                    append_line(out,
                                "        if (field == nullptr || field->message() == nullptr) {");
                    append_line(
                        out,
                        "            return tinyrpc::ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD;");
                    append_line(out, "        }");
                    append_line(out, "        const tinyrpc::Expected<void> converted =");
                    append_line(out, "            from_message(*field->message(), " + member +
                                         ", schema);");
                    append_line(out, "        if (!converted) {");
                    append_line(out, "            return converted.error();");
                    append_line(out, "        }");
                    break;
                case FieldLabel::OPTIONAL:
                    append_line(out,
                                "        if (field != nullptr && field->message() != nullptr) {");
                    append_line(out, "            " + member + ".emplace();");
                    append_line(out, "            const tinyrpc::Expected<void> converted =");
                    append_line(out, "                from_message(*field->message(), *" + member +
                                         ", schema);");
                    append_line(out, "            if (!converted) {");
                    append_line(out, "                return converted.error();");
                    append_line(out, "            }");
                    append_line(out, "        }");
                    break;
                case FieldLabel::REPEATED:
                    append_line(out, "        if (field != nullptr) {");
                    append_line(out, "            " + member + ".clear();");
                    append_line(out, "            " + member + ".reserve(field->element_count());");
                    append_line(
                        out,
                        "            for (std::size_t index = 0; index < field->element_count();\n"
                        "                 ++index) {");
                    append_line(
                        out, "                if (field->element(index).message() == nullptr) {");
                    append_line(out,
                                "                    return "
                                "tinyrpc::ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;");
                    append_line(out, "                }");
                    append_line(out, "                " + member + ".emplace_back();");
                    append_line(
                        out,
                        "                const tinyrpc::Expected<void> converted = from_message(");
                    append_line(out, "                    *field->element(index).message(), " +
                                         member + ".back(), schema);");
                    append_line(out, "                if (!converted) {");
                    append_line(out, "                    return converted.error();");
                    append_line(out, "                }");
                    append_line(out, "            }");
                    append_line(out, "        }");
                    break;
            }
        } else {
            std::string reader;
            if (is_borrowed_string(field)) {
                reader = "%s.as_string_view()";
            } else if (field.type == FieldType::ENUM) {
                const std::string enum_name = field.enum_type != nullptr
                                                  ? cpp_type_name(field.enum_type->name)
                                                  : std::string("std::int32_t");
                reader = "static_cast<" + enum_name + ">(%s.as_int64())";
            } else {
                reader = reader_expression(field.type, "%s");
            }
            const auto read_from = [&reader](const std::string& source) {
                std::string text = reader;
                const std::size_t placeholder = text.find("%s");
                text.replace(placeholder, 2, source);
                return text;
            };

            switch (field.label) {
                case FieldLabel::REQUIRED:
                    append_line(out, "        if (field == nullptr || !field->has_value()) {");
                    append_line(
                        out,
                        "            return tinyrpc::ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD;");
                    append_line(out, "        }");
                    append_line(out, "        " + member + " = " + read_from("(*field)") + ";");
                    break;
                case FieldLabel::OPTIONAL:
                    if (!field.explicit_presence) {
                        append_line(out, "        if (field != nullptr && field->has_value()) {");
                        append_line(out,
                                    "            " + member + " = " + read_from("(*field)") + ";");
                        append_line(out, "        } else {");
                        append_line(out,
                                    "            " + member + " = " + cpp_zero_value(field) + ";");
                        append_line(out, "        }");
                    } else {
                        append_line(out, "        if (field != nullptr && field->has_value()) {");
                        append_line(out,
                                    "            " + member + " = " + read_from("(*field)") + ";");
                        append_line(out, "        }");
                    }
                    break;
                case FieldLabel::REPEATED:
                    append_line(out, "        if (field != nullptr) {");
                    append_line(out, "            " + member + ".clear();");
                    append_line(out, "            " + member + ".reserve(field->element_count());");
                    append_line(
                        out,
                        "            for (std::size_t index = 0; index < field->element_count();\n"
                        "                 ++index) {");
                    append_line(out, "                " + member + ".push_back(" +
                                         read_from("field->element(index)") + ");");
                    append_line(out, "            }");
                    append_line(out, "        }");
                    break;
            }
        }
        append_line(out, "    }");
    }
    append_line(out, "    return tinyrpc::make_ok();");
    append_line(out, "}");
    out.push_back('\n');
}

inline void emit_descriptor(std::string& out, const MessageDescriptor& message) {
    const std::string name = cpp_type_name(message.name);
    out += "inline const tinyrpc::idl::MessageDescriptor* " + name + "::descriptor(\n";
    out += "    const tinyrpc::idl::Schema& schema) noexcept {\n";
    append_line(out, "    return schema.find_message(kIdlName);");
    append_line(out, "}");
    out.push_back('\n');
}

inline void emit_encode_decode(std::string& out, const MessageDescriptor& message) {
    const std::string name = cpp_type_name(message.name);
    out += "inline tinyrpc::Expected<void> encode(const " + name +
           "& value, const tinyrpc::idl::Schema& schema,\n";
    out += "                                    tinyrpc::Buffer& output) {\n";
    append_line(out, "    const tinyrpc::idl::MessageDescriptor* descriptor =");
    append_line(out, "        " + name + "::descriptor(schema);");
    append_line(out, "    if (descriptor == nullptr) {");
    append_line(out, "        return tinyrpc::ErrorCode::IDL_UNKNOWN_TYPE;");
    append_line(out, "    }");
    append_line(out, "    tinyrpc::idl::DynamicMessage message(descriptor);");
    append_line(out, "    to_message(value, message, schema);");
    append_line(out, "    return tinyrpc::idl::encode_message(message, output);");
    append_line(out, "}");
    out.push_back('\n');

    out += "inline tinyrpc::Expected<void> decode(tinyrpc::BufferView input,\n";
    out += "                                    const tinyrpc::idl::Schema& schema,\n";
    out += "                                    " + name + "& value) {\n";
    append_line(out, "    const tinyrpc::idl::MessageDescriptor* descriptor =");
    append_line(out, "        " + name + "::descriptor(schema);");
    append_line(out, "    if (descriptor == nullptr) {");
    append_line(out, "        return tinyrpc::ErrorCode::IDL_UNKNOWN_TYPE;");
    append_line(out, "    }");
    append_line(out, "    tinyrpc::idl::DynamicMessage message(descriptor);");
    append_line(out, "    const tinyrpc::Expected<void> decoded =");
    append_line(out, "        tinyrpc::idl::decode_message(input, message);");
    append_line(out, "    if (!decoded) {");
    append_line(out, "        return decoded.error();");
    append_line(out, "    }");
    append_line(out, "    return from_message(message, value, schema);");
    append_line(out, "}");
    out.push_back('\n');
}

}  // namespace detail

// Generates a self contained C++17 header with one struct per message, one
// enum class per enum, and to_message / from_message / encode / decode helpers
// driven by the descriptors of the given schema.
inline Expected<std::string> generate_header(const Schema& schema,
                                             const GeneratorOptions& options) {
    if (options.header_guard.empty()) {
        return ErrorCode::IDL_SYNTAX_ERROR;
    }

    const Expected<void> types = detail::validate_message_types(schema);
    if (!types) {
        return types.error();
    }

    std::vector<const MessageDescriptor*> ordered;
    const Expected<void> ordered_result = detail::order_messages(schema, ordered);
    if (!ordered_result) {
        return ordered_result.error();
    }

    const std::string& guard = options.header_guard;
    std::string out;
    out += "// Generated by tinyrpc idlc";
    if (!options.source_name.empty()) {
        out += " from " + options.source_name;
    }
    out += ". Do not edit.\n";
    detail::append_line(out, "// clang-format off");
    detail::append_line(out, "#ifndef " + guard);
    detail::append_line(out, "#define " + guard);
    out.push_back('\n');
    detail::append_line(out, "#include <cstddef>");
    detail::append_line(out, "#include <cstdint>");
    detail::append_line(out, "#include <limits>");
    detail::append_line(out, "#include <map>");
    detail::append_line(out, "#include <optional>");
    detail::append_line(out, "#include <string>");
    detail::append_line(out, "#include <string_view>");
    detail::append_line(out, "#include <vector>");
    out.push_back('\n');
    detail::append_line(out, "#include \"tinyrpc/error_code.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/expected.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/binary_codec.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/descriptor.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/dynamic_message.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/schema.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/util/buffer.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/util/buffer_view.hpp\"");
    out.push_back('\n');

    if (!options.namespace_name.empty()) {
        detail::append_line(out, "namespace " + options.namespace_name + " {");
        out.push_back('\n');
    }

    for (std::size_t index = 0; index < schema.enum_count(); ++index) {
        detail::emit_enum(out, *schema.enum_at(index));
    }

    for (const MessageDescriptor* message : ordered) {
        detail::append_line(out, "struct " + detail::cpp_type_name(message->name) + ";");
    }
    out.push_back('\n');

    for (const MessageDescriptor* message : ordered) {
        detail::emit_struct(out, *message);
    }

    for (const MessageDescriptor* message : ordered) {
        detail::emit_descriptor(out, *message);
        detail::emit_to_message(out, *message);
        detail::emit_from_message(out, *message);
        detail::emit_encode_decode(out, *message);
    }

    if (!options.namespace_name.empty()) {
        detail::append_line(out, "}  // namespace " + options.namespace_name);
        out.push_back('\n');
    }
    detail::append_line(out, "#endif  // " + guard);
    return out;
}

namespace detail {

inline void emit_client_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request =
        method.request != nullptr ? cpp_type_name(method.request->name) : "void";
    const std::string response =
        method.response != nullptr ? cpp_type_name(method.response->name) : "void";
    out += "    tinyrpc::Expected<" + response + "> " + name + "(const " + request +
           "& request) const {\n";
    append_line(out, "        tinyrpc::Buffer payload;");
    append_line(
        out, "        const tinyrpc::Expected<void> encoded = encode(request, schema_, payload);");
    append_line(out, "        if (!encoded) {");
    append_line(out, "            return encoded.error();");
    append_line(out, "        }");
    append_line(out, "        tinyrpc::Expected<tinyrpc::Buffer> reply =");
    append_line(out, "            call_(service_name(), \"" + name + "\", payload.view());");
    append_line(out, "        if (!reply) {");
    append_line(out, "            return reply.error();");
    append_line(out, "        }");
    append_line(out, "        " + response + " response;");
    append_line(out, "        const tinyrpc::Expected<void> decoded =");
    append_line(out, "            decode(reply->view(), schema_, response);");
    append_line(out, "        if (!decoded) {");
    append_line(out, "            return decoded.error();");
    append_line(out, "        }");
    append_line(out, "        return response;");
    append_line(out, "    }");
    out.push_back('\n');
}

inline void emit_server_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request =
        method.request != nullptr ? cpp_type_name(method.request->name) : "void";
    const std::string response =
        method.response != nullptr ? cpp_type_name(method.response->name) : "void";
    out += "    virtual tinyrpc::Expected<" + response + "> " + name + "(const " + request +
           "& request) = 0;\n";
}

inline void emit_dispatch_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request =
        method.request != nullptr ? cpp_type_name(method.request->name) : "void";
    const std::string response =
        method.response != nullptr ? cpp_type_name(method.response->name) : "void";
    append_line(out, "        if (method == \"" + name + "\") {");
    append_line(out, "            " + request + " decoded;");
    append_line(out, "            const tinyrpc::Expected<void> status =");
    append_line(out, "                decode(request, schema_, decoded);");
    append_line(out, "            if (!status) {");
    append_line(out, "                return status.error();");
    append_line(out, "            }");
    append_line(out, "            tinyrpc::Expected<" + response + "> result = service_." + name +
                         "(decoded);");
    append_line(out, "            if (!result) {");
    append_line(out, "                return result.error();");
    append_line(out, "            }");
    append_line(out, "            tinyrpc::Buffer payload;");
    append_line(out, "            const tinyrpc::Expected<void> encoded =");
    append_line(out, "                encode(*result, schema_, payload);");
    append_line(out, "            if (!encoded) {");
    append_line(out, "                return encoded.error();");
    append_line(out, "            }");
    append_line(out, "            return payload;");
    append_line(out, "        }");
}

inline void emit_dispatch_into_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request =
        method.request != nullptr ? cpp_type_name(method.request->name) : "void";
    const std::string response =
        method.response != nullptr ? cpp_type_name(method.response->name) : "void";
    append_line(out, "        if (method == \"" + name + "\") {");
    append_line(out, "            " + request + " decoded;");
    append_line(out, "            const tinyrpc::Expected<void> status =");
    append_line(out, "                decode(request, schema_, decoded);");
    append_line(out, "            if (!status) {");
    append_line(out, "                return status.error();");
    append_line(out, "            }");
    append_line(out, "            tinyrpc::Expected<" + response + "> result = service_." + name +
                         "(decoded);");
    append_line(out, "            if (!result) {");
    append_line(out, "                return result.error();");
    append_line(out, "            }");
    // Encoded straight into the caller's buffer: the server hands one it already owns, so
    // the reply bytes and the storage they live in do not have to change hands.
    append_line(out, "            return encode(*result, schema_, out);");
    append_line(out, "        }");
}

// The unary dispatcher that answers into a buffer the caller owns. Kept separate from
// dispatch() rather than replacing it, because a caller that wants a private buffer (a test,
// a router) keeps the form it already had, and the two bodies cannot drift: dispatch() is
// generated from the same emitter, one method at a time.
inline void emit_dispatch_into_body(std::string& out, const ServiceDescriptor& service) {
    append_line(out,
                "    // Encodes the reply straight into `out`, which the caller may reuse across");
    append_line(out, "    // calls. An unknown method leaves `out` untouched.");
    append_line(out, "    tinyrpc::Expected<void> dispatch_into(");
    append_line(out,
                "        std::string_view method, tinyrpc::BufferView request, "
                "tinyrpc::Buffer& out) const {");
    for (std::size_t index = 0; index < service.method_count; ++index) {
        const MethodDescriptor& method = service.methods[index];
        if (!method.streaming()) {
            emit_dispatch_into_method(out, method);
        }
    }
    append_line(out, "        return tinyrpc::ErrorCode::METHOD_NOT_FOUND;");
    append_line(out, "    }");
    out.push_back('\n');
}

inline bool service_has_streams(const ServiceDescriptor& service) noexcept {
    for (std::size_t index = 0; index < service.method_count; ++index) {
        if (service.methods[index].streaming()) {
            return true;
        }
    }
    return false;
}

inline std::string type_name(const MessageDescriptor* message) {
    return message != nullptr ? cpp_type_name(message->name) : std::string("void");
}

// The client half of a streaming method. Four generated members rather than one: opening
// is the only step that talks to the facade (the injected `OpenStream`), sending and
// receiving are payload codec work on a handle the caller already owns, and keeping them
// apart is what lets a caller write its own loop.
//
// `OpenStream` returns the handle by unique_ptr because the handle owns a pooled
// connection: the generated stub must be able to hand the caller something whose lifetime
// decides when that connection goes back, and a raw interface reference could not.
inline void emit_client_stream_methods(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request = type_name(method.request);
    const std::string response = type_name(method.response);
    const std::string handle = "tinyrpc::idl::MessageStream";

    if (!method.client_streaming) {
        // A unary request is the first message, and sending it with the open saves a
        // round trip; a streaming request has no such first message to send, so the
        // caller opens and then sends.
        out += "    tinyrpc::Expected<std::unique_ptr<" + handle + ">> open_" + name + "(\n";
        out += "        const " + request + "& first) const {\n";
    } else {
        out +=
            "    tinyrpc::Expected<std::unique_ptr<" + handle + ">> open_" + name + "() const {\n";
    }
    append_line(out, "        if (!open_) {");
    append_line(out, "            return tinyrpc::ErrorCode::INVALID_ARGUMENT;");
    append_line(out, "        }");
    if (!method.client_streaming) {
        append_line(out, "        tinyrpc::Buffer payload;");
        append_line(
            out,
            "        const tinyrpc::Expected<void> encoded = encode(first, schema_, payload);");
        append_line(out, "        if (!encoded) {");
        append_line(out, "            return encoded.error();");
        append_line(out, "        }");
        append_line(out, "        return open_(service_name(), \"" + name + "\", payload.view());");
    } else {
        append_line(
            out, "        return open_(service_name(), \"" + name + "\", tinyrpc::BufferView{});");
    }
    append_line(out, "    }");
    out.push_back('\n');

    out += "    tinyrpc::Expected<void> send_" + name + "(" + handle + "& stream,\n";
    out += "        const " + request + "& message) const {\n";
    append_line(out, "        tinyrpc::Buffer payload;");
    append_line(
        out, "        const tinyrpc::Expected<void> encoded = encode(message, schema_, payload);");
    append_line(out, "        if (!encoded) {");
    append_line(out, "            return encoded.error();");
    append_line(out, "        }");
    append_line(out, "        return stream.send(payload.view());");
    append_line(out, "    }");
    out.push_back('\n');

    out += "    tinyrpc::Expected<bool> recv_" + name + "(" + handle + "& stream,\n";
    out += "        " + response + "& message) const {\n";
    append_line(out, "        tinyrpc::Buffer payload;");
    append_line(out, "        const tinyrpc::Expected<bool> received = stream.recv(payload);");
    append_line(out, "        if (!received) {");
    append_line(out, "            return received.error();");
    append_line(out, "        }");
    append_line(out, "        if (!received.value()) {");
    append_line(out, "            return false;");
    append_line(out, "        }");
    append_line(out,
                "        const tinyrpc::Expected<void> decoded = decode(payload.view(), schema_, "
                "message);");
    append_line(out, "        if (!decoded) {");
    append_line(out, "            return decoded.error();");
    append_line(out, "        }");
    append_line(out, "        return true;");
    append_line(out, "    }");
    out.push_back('\n');
}

// The server half: one virtual per streaming method, taking the bytes stream instead of
// a typed request. Typed access is the two static helpers below, which is why the virtual
// stays a plain method and the generated dispatcher never has to guess a method's shape.
inline void emit_server_stream_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    out += "    virtual tinyrpc::Expected<void> " + name +
           "(tinyrpc::idl::MessageStream& stream) = 0;\n";
}

inline void emit_dispatch_stream_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    append_line(out, "        if (method == \"" + name + "\") {");
    append_line(
        out, "            const tinyrpc::Expected<void> result = service_." + name + "(stream);");
    append_line(out, "            if (!result) {");
    append_line(out, "                (void)stream.fail(result.error());");
    append_line(out, "            }");
    append_line(out, "            return;");
    append_line(out, "        }");
}

// Typed send/receive over the byte stream, generated on both roles: the sequence is
// always encode-then-send or receive-then-decode, and nobody should have to retype it.
inline void emit_codec_helpers(std::string& out, const MethodDescriptor& method, bool is_static) {
    const std::string name(method.name);
    const std::string request = type_name(method.request);
    const std::string response = type_name(method.response);
    const std::string handle = "tinyrpc::idl::MessageStream";
    // A static helper takes the schema it must decode against; the member one has its own.
    const std::string prefix = is_static ? "    static " : "    ";
    const std::string schema_param = is_static ? "const tinyrpc::idl::Schema& schema, " : "";
    const std::string schema_expr = is_static ? "schema" : "schema_";

    append_line(out, prefix + "tinyrpc::Expected<bool> recv_" + name + "(" + schema_param + handle +
                         "& stream,");
    append_line(out, "        " + response + "& message) {");
    append_line(out, "        tinyrpc::Buffer payload;");
    append_line(out, "        const tinyrpc::Expected<bool> received = stream.recv(payload);");
    append_line(out, "        if (!received) {");
    append_line(out, "            return received.error();");
    append_line(out, "        }");
    append_line(out, "        if (!received.value()) {");
    append_line(out, "            return false;");
    append_line(out, "        }");
    append_line(out, "        const tinyrpc::Expected<void> decoded =");
    append_line(out, "            decode(payload.view(), " + schema_expr + ", message);");
    append_line(out, "        if (!decoded) {");
    append_line(out, "            return decoded.error();");
    append_line(out, "        }");
    append_line(out, "        return true;");
    append_line(out, "    }");
    out.push_back('\n');

    append_line(out, prefix + "tinyrpc::Expected<void> send_" + name + "(" + schema_param + handle +
                         "& stream,");
    append_line(out, "        const " + request + "& message) {");
    append_line(out, "        tinyrpc::Buffer payload;");
    append_line(out, "        const tinyrpc::Expected<void> encoded =");
    append_line(out, "            encode(message, " + schema_expr + ", payload);");
    append_line(out, "        if (!encoded) {");
    append_line(out, "            return encoded.error();");
    append_line(out, "        }");
    append_line(out, "        return stream.send(payload.view());");
    append_line(out, "    }");
    out.push_back('\n');
}

inline void emit_client_service(std::string& out, const ServiceDescriptor& service) {
    const std::string name(service.name);
    const bool streaming = service_has_streams(service);
    out += "class " + name + "Client {\n";
    append_line(out, "public:");
    append_line(out, "    using Call = std::function<tinyrpc::Expected<tinyrpc::Buffer>(");
    append_line(out, "        std::string_view service, std::string_view method,");
    append_line(out, "        tinyrpc::BufferView request)>;");
    if (streaming) {
        // Injected exactly like Call: the stub knows how to encode a message and what a
        // method is called, and nothing about pooling, balancing or tracing.
        append_line(out, "    using OpenStream = std::function<");
        append_line(out,
                    "        tinyrpc::Expected<std::unique_ptr<tinyrpc::idl::MessageStream>>(");
        append_line(out, "            std::string_view service, std::string_view method,");
        append_line(out, "            tinyrpc::BufferView first)>;");
    }
    out.push_back('\n');
    append_line(out, "    " + name + "Client(Call call, const tinyrpc::idl::Schema& schema)");
    append_line(out, "        : call_(std::move(call)), schema_(schema) {}");
    if (streaming) {
        append_line(out,
                    "    " + name + "Client(OpenStream open, const tinyrpc::idl::Schema& schema)");
        append_line(out, "        : open_(std::move(open)), schema_(schema) {}");
        out.push_back('\n');
        append_line(out, "    " + name + "Client(Call call, OpenStream open,");
        append_line(out, "        const tinyrpc::idl::Schema& schema)");
        append_line(out,
                    "        : call_(std::move(call)), open_(std::move(open)), schema_(schema) {}");
    }
    out.push_back('\n');
    append_line(out, "    static constexpr std::string_view service_name() noexcept {");
    append_line(out, "        return \"" + name + "\";");
    append_line(out, "    }");
    out.push_back('\n');
    for (std::size_t index = 0; index < service.method_count; ++index) {
        const MethodDescriptor& method = service.methods[index];
        if (method.streaming()) {
            emit_client_stream_methods(out, method);
        } else {
            emit_client_method(out, method);
        }
    }
    append_line(out, "private:");
    if (!streaming) {
        append_line(out, "    Call call_;");
        append_line(out, "    const tinyrpc::idl::Schema& schema_;");
        append_line(out, "};");
        out.push_back('\n');
        return;
    }
    append_line(out, "    Call call_;");
    append_line(out, "    OpenStream open_;");
    append_line(out, "    const tinyrpc::idl::Schema& schema_;");
    append_line(out, "};");
    out.push_back('\n');
}

// Registration is a template so the generated header never includes the server: the caller
// passes whatever owns services, and `Server::ServerStream` names the type. One entry point
// for every shape, because the server keys on the service name and a generated stub should
// not make the caller pick between two registries.
inline void emit_register_with(std::string& out, bool has_unary, bool streaming) {
    append_line(out,
                "    // Binds every method of this service to `server`, which must outlive this");
    append_line(out, "    // dispatcher. A service that both streams and answers unary methods is");
    append_line(out, "    // registered once, with both handlers.");
    append_line(out, "    template <typename Server>");
    append_line(out, "    tinyrpc::Expected<void> register_with(Server& server) const {");
    if (has_unary) {
        append_line(out, "        auto unary = [this](std::string_view method,");
        append_line(out, "                           tinyrpc::BufferView request) {");
        append_line(out, "            return dispatch(method, request);");
        append_line(out, "        };");
    }
    if (streaming) {
        append_line(out, "        auto streams = [this](typename Server::ServerStream stream) {");
        append_line(out, "            dispatch_stream(stream.method(), stream);");
        append_line(out, "        };");
    }
    if (has_unary && streaming) {
        append_line(out,
                    "        return server.register_mixed_service(std::string(service_name()),");
        append_line(out, "            std::move(unary), std::move(streams));");
    } else if (has_unary) {
        append_line(out, "        return server.register_service(std::string(service_name()),");
        append_line(out, "            std::move(unary));");
    } else {
        append_line(out,
                    "        return server.register_stream_service(std::string(service_name()),");
        append_line(out, "            std::move(streams));");
    }
    append_line(out, "    }");
    out.push_back('\n');
}

// The in-place registration. Separate from register_with so a Server that only knows the
// Buffer-returning entry points keeps compiling: a caller opts in by calling this one.
inline void emit_register_in_place_with(std::string& out, bool has_unary, bool streaming) {
    append_line(out,
                "    // Same binding as register_with, but the unary half encodes into a buffer");
    append_line(out,
                "    // the server owns and reuses, so a steady reply stream allocates once per");
    append_line(out, "    // connection instead of once per request.");
    append_line(out, "    template <typename Server>");
    append_line(out, "    tinyrpc::Expected<void> register_in_place_with(Server& server) const {");
    if (has_unary) {
        append_line(out, "        auto unary = [this](std::string_view method,");
        append_line(out, "                           tinyrpc::BufferView request,");
        append_line(out, "                           tinyrpc::Buffer& out) {");
        append_line(out, "            return dispatch_into(method, request, out);");
        append_line(out, "        };");
    }
    if (streaming) {
        append_line(out, "        auto streams = [this](typename Server::ServerStream stream) {");
        append_line(out, "            dispatch_stream(stream.method(), stream);");
        append_line(out, "        };");
    }
    if (has_unary && streaming) {
        append_line(out,
                    "        return server.register_mixed_service(std::string(service_name()),");
        append_line(out, "            std::move(unary), std::move(streams));");
    } else if (has_unary) {
        append_line(out,
                    "        return server.register_in_place_service(std::string(service_name()),");
        append_line(out, "            std::move(unary));");
    } else {
        append_line(out,
                    "        return server.register_stream_service(std::string(service_name()),");
        append_line(out, "            std::move(streams));");
    }
    append_line(out, "    }");
    out.push_back('\n');
}

inline void emit_server_service(std::string& out, const ServiceDescriptor& service) {
    const std::string name(service.name);
    const bool streaming = service_has_streams(service);
    out += "class " + name + " {\n";
    append_line(out, "public:");
    out += "    virtual ~" + name + "() = default;\n";
    out.push_back('\n');
    for (std::size_t index = 0; index < service.method_count; ++index) {
        const MethodDescriptor& method = service.methods[index];
        if (method.streaming()) {
            emit_server_stream_method(out, method);
        } else {
            emit_server_method(out, method);
        }
    }
    append_line(out, "};");
    out.push_back('\n');

    out += "class " + name + "Dispatcher {\n";
    append_line(out, "public:");
    append_line(out, "    " + name + "Dispatcher(" + name +
                         "& service, const tinyrpc::idl::Schema& schema)");
    append_line(out, "        : service_(service), schema_(schema) {}");
    out.push_back('\n');
    append_line(out, "    static constexpr std::string_view service_name() noexcept {");
    append_line(out, "        return \"" + name + "\";");
    append_line(out, "    }");
    out.push_back('\n');
    if (!streaming) {
        append_line(out, "    tinyrpc::Expected<tinyrpc::Buffer> dispatch(");
        append_line(out, "        std::string_view method, tinyrpc::BufferView request) const {");
        for (std::size_t index = 0; index < service.method_count; ++index) {
            emit_dispatch_method(out, service.methods[index]);
        }
        append_line(out, "        return tinyrpc::ErrorCode::METHOD_NOT_FOUND;");
        append_line(out, "    }");
        out.push_back('\n');
        emit_dispatch_into_body(out, service);
        emit_register_with(out, true, false);
        emit_register_in_place_with(out, true, false);
        append_line(out, "private:");
        append_line(out, "    " + name + "& service_;");
        append_line(out, "    const tinyrpc::idl::Schema& schema_;");
        append_line(out, "};");
        out.push_back('\n');
        return;
    }

    // A service that has both kinds needs both entries: the unary one answers with a
    // Buffer, the streaming one owns the handle for as long as its handler runs.
    bool has_unary = false;
    for (std::size_t index = 0; index < service.method_count; ++index) {
        if (!service.methods[index].streaming()) {
            has_unary = true;
        }
    }
    if (has_unary) {
        append_line(out, "    tinyrpc::Expected<tinyrpc::Buffer> dispatch(");
        append_line(out, "        std::string_view method, tinyrpc::BufferView request) const {");
        for (std::size_t index = 0; index < service.method_count; ++index) {
            const MethodDescriptor& method = service.methods[index];
            if (!method.streaming()) {
                emit_dispatch_method(out, method);
            }
        }
        append_line(out, "        return tinyrpc::ErrorCode::METHOD_NOT_FOUND;");
        append_line(out, "    }");
        out.push_back('\n');
        emit_dispatch_into_body(out, service);
    }
    append_line(out, "    void dispatch_stream(");
    append_line(out,
                "        std::string_view method, tinyrpc::idl::MessageStream& stream) const {");
    for (std::size_t index = 0; index < service.method_count; ++index) {
        const MethodDescriptor& method = service.methods[index];
        if (method.streaming()) {
            emit_dispatch_stream_method(out, method);
        }
    }
    append_line(out, "        (void)stream.fail(tinyrpc::ErrorCode::METHOD_NOT_FOUND);");
    append_line(out, "    }");
    out.push_back('\n');
    emit_register_with(out, has_unary, true);
    emit_register_in_place_with(out, has_unary, true);
    for (std::size_t index = 0; index < service.method_count; ++index) {
        const MethodDescriptor& method = service.methods[index];
        if (method.streaming()) {
            emit_codec_helpers(out, method, true);
        }
    }
    append_line(out, "private:");
    append_line(out, "    " + name + "& service_;");
    append_line(out, "    const tinyrpc::idl::Schema& schema_;");
    append_line(out, "};");
    out.push_back('\n');
}

}  // namespace detail

// Generates a client or server service header from the service descriptors of
// the schema. The file includes the message header named in options.include_name
// and only declares its own side of the service, so client and server targets
// never pull in each other's dependencies.
inline Expected<std::string> generate_service_header(const Schema& schema,
                                                     const GeneratorOptions& options,
                                                     ServiceRole role) {
    if (options.header_guard.empty() || options.include_name.empty()) {
        return ErrorCode::IDL_SYNTAX_ERROR;
    }

    std::string out;
    out += role == ServiceRole::Client ? "// Generated tinyrpc client stubs by idlc"
                                       : "// Generated tinyrpc server stubs by idlc";
    if (!options.source_name.empty()) {
        out += " from " + options.source_name;
    }
    out += ". Do not edit.\n";
    detail::append_line(out, "// clang-format off");
    detail::append_line(out, "#ifndef " + options.header_guard);
    detail::append_line(out, "#define " + options.header_guard);
    out.push_back('\n');
    detail::append_line(out, "#include <functional>");
    detail::append_line(out, "#include <memory>");
    detail::append_line(out, "#include <string_view>");
    detail::append_line(out, "#include <utility>");
    out.push_back('\n');
    detail::append_line(out, "#include \"tinyrpc/error_code.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/expected.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/message_stream.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/idl/schema.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/util/buffer.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/util/buffer_view.hpp\"");
    detail::append_line(out, "#include \"" + options.include_name + "\"");
    out.push_back('\n');

    if (!options.namespace_name.empty()) {
        detail::append_line(out, "namespace " + options.namespace_name + " {");
        out.push_back('\n');
    }
    for (std::size_t index = 0; index < schema.service_count(); ++index) {
        const ServiceDescriptor* service = schema.service_at(index);
        if (role == ServiceRole::Client) {
            detail::emit_client_service(out, *service);
        } else {
            detail::emit_server_service(out, *service);
        }
    }
    if (!options.namespace_name.empty()) {
        detail::append_line(out, "}  // namespace " + options.namespace_name);
        out.push_back('\n');
    }
    detail::append_line(out, "#endif  // " + options.header_guard);
    return out;
}

}  // namespace tinyrpc::idl::internal

#endif  // TINYRPC_IDL_GENERATOR_HPP
