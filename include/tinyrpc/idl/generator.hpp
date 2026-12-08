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

namespace tinyrpc::idl {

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
            break;
    }
    return "void";
}

inline std::string cpp_value_type(const FieldDescriptor& field) {
    std::string inner;
    if (field.type == FieldType::ENUM) {
        inner = field.enum_type != nullptr ? std::string(field.enum_type->name) : "std::int32_t";
    } else if (field.type == FieldType::MESSAGE) {
        inner = field.message_type != nullptr ? std::string(field.message_type->name) : "void";
    } else {
        inner = cpp_scalar_type(field.type);
    }
    switch (field.label) {
        case FieldLabel::OPTIONAL:
            return "std::optional<" + inner + ">";
        case FieldLabel::REQUIRED:
            return inner;
        case FieldLabel::REPEATED:
            return "std::vector<" + inner + ">";
    }
    return inner;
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
            break;
    }
    return "set_int64";
}

// Expression that converts a C++ field value into the setter argument.
inline std::string setter_argument(FieldType type, std::string_view expression) {
    const std::string source(expression);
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
            break;
    }
    return source;
}

// Expression that reads a scalar field value from `source`, a FieldValue
// expression. Enum fields are handled separately because they need a cast.
inline std::string reader_expression(FieldType type, std::string_view source) {
    const std::string value(source);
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
            break;
    }
    return value + ".as_int64()";
}

// Emits messages in dependency order so a struct can hold nested messages by
// value. Cyclic message graphs are rejected.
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
            if (field.type != FieldType::MESSAGE || field.message_type == nullptr) {
                continue;
            }
            const auto it = by_name.find(field.message_type->name);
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
    out += "enum class " + std::string(enumeration.name) + " : std::int32_t {\n";
    for (std::size_t index = 0; index < enumeration.value_count; ++index) {
        const EnumValueDescriptor& value = enumeration.values[index];
        out += "    " + std::string(value.name) + " = " + std::to_string(value.number) + ",\n";
    }
    append_line(out, "};");
    out.push_back('\n');
}

inline void emit_struct(std::string& out, const MessageDescriptor& message) {
    const std::string name(message.name);
    out += "struct " + name + " {\n";
    out += "    static constexpr const char* kIdlName = \"" + name + "\";\n";
    out.push_back('\n');
    if (message.field_count == 0) {
        append_line(out, "    // No fields.");
    }
    for (std::size_t index = 0; index < message.field_count; ++index) {
        const FieldDescriptor& field = message.fields[index];
        out += "    " + cpp_value_type(field) + " " + std::string(field.name) + ";  // " +
               std::to_string(field.number) + "\n";
    }
    out.push_back('\n');
    out += "    static const tinyrpc::idl::MessageDescriptor* descriptor(\n";
    out += "        const tinyrpc::idl::Schema& schema) noexcept;\n";
    append_line(out, "};");
    out.push_back('\n');
}

inline void emit_to_message(std::string& out, const MessageDescriptor& message) {
    const std::string name(message.name);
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

        if (field.type == FieldType::MESSAGE) {
            const std::string nested(field.message_type->name);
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

        const std::string setter = field_setter(field.type);
        switch (field.label) {
            case FieldLabel::REQUIRED:
                out += "    out.mutable_field(" + number + ")->" + setter + "(" +
                       setter_argument(field.type, member) + ");\n";
                break;
            case FieldLabel::OPTIONAL:
                out += "    if (" + member + ".has_value()) {\n";
                out += "        out.mutable_field(" + number + ")->" + setter + "(" +
                       setter_argument(field.type, "*" + member) + ");\n";
                append_line(out, "    }");
                break;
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
    const std::string name(message.name);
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
            const std::string reader =
                field.type == FieldType::ENUM
                    ? "static_cast<" +
                          std::string(field.enum_type != nullptr ? field.enum_type->name
                                                                 : "std::int32_t") +
                          ">(%s.as_int64())"
                    : reader_expression(field.type, "%s");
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
                    append_line(out, "        if (field != nullptr && field->has_value()) {");
                    append_line(out, "            " + member + " = " + read_from("(*field)") + ";");
                    append_line(out, "        }");
                    break;
                case FieldLabel::REPEATED:
                    append_line(out, "        if (field != nullptr) {");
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
    const std::string name(message.name);
    out += "inline const tinyrpc::idl::MessageDescriptor* " + name + "::descriptor(\n";
    out += "    const tinyrpc::idl::Schema& schema) noexcept {\n";
    append_line(out, "    return schema.find_message(kIdlName);");
    append_line(out, "}");
    out.push_back('\n');
}

inline void emit_encode_decode(std::string& out, const MessageDescriptor& message) {
    const std::string name(message.name);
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
        detail::append_line(out, "struct " + std::string(message->name) + ";");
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
    const std::string request(method.request != nullptr ? method.request->name : "void");
    const std::string response(method.response != nullptr ? method.response->name : "void");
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
    const std::string request(method.request != nullptr ? method.request->name : "void");
    const std::string response(method.response != nullptr ? method.response->name : "void");
    out += "    virtual tinyrpc::Expected<" + response + "> " + name + "(const " + request +
           "& request) = 0;\n";
}

inline void emit_dispatch_method(std::string& out, const MethodDescriptor& method) {
    const std::string name(method.name);
    const std::string request(method.request != nullptr ? method.request->name : "void");
    const std::string response(method.response != nullptr ? method.response->name : "void");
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

inline void emit_client_service(std::string& out, const ServiceDescriptor& service) {
    const std::string name(service.name);
    out += "class " + name + "Client {\n";
    append_line(out, "public:");
    append_line(out, "    using Call = std::function<tinyrpc::Expected<tinyrpc::Buffer>(");
    append_line(out, "        std::string_view service, std::string_view method,");
    append_line(out, "        tinyrpc::BufferView request)>;");
    out.push_back('\n');
    append_line(out, "    " + name + "Client(Call call, const tinyrpc::idl::Schema& schema)");
    append_line(out, "        : call_(std::move(call)), schema_(schema) {}");
    out.push_back('\n');
    append_line(out, "    static constexpr std::string_view service_name() noexcept {");
    append_line(out, "        return \"" + name + "\";");
    append_line(out, "    }");
    out.push_back('\n');
    for (std::size_t index = 0; index < service.method_count; ++index) {
        emit_client_method(out, service.methods[index]);
    }
    append_line(out, "private:");
    append_line(out, "    Call call_;");
    append_line(out, "    const tinyrpc::idl::Schema& schema_;");
    append_line(out, "};");
    out.push_back('\n');
}

inline void emit_server_service(std::string& out, const ServiceDescriptor& service) {
    const std::string name(service.name);
    out += "class " + name + " {\n";
    append_line(out, "public:");
    out += "    virtual ~" + name + "() = default;\n";
    out.push_back('\n');
    for (std::size_t index = 0; index < service.method_count; ++index) {
        emit_server_method(out, service.methods[index]);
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
    append_line(out, "    tinyrpc::Expected<tinyrpc::Buffer> dispatch(");
    append_line(out, "        std::string_view method, tinyrpc::BufferView request) const {");
    for (std::size_t index = 0; index < service.method_count; ++index) {
        emit_dispatch_method(out, service.methods[index]);
    }
    append_line(out, "        return tinyrpc::ErrorCode::METHOD_NOT_FOUND;");
    append_line(out, "    }");
    out.push_back('\n');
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
    detail::append_line(out, "#include <string_view>");
    detail::append_line(out, "#include <utility>");
    out.push_back('\n');
    detail::append_line(out, "#include \"tinyrpc/error_code.hpp\"");
    detail::append_line(out, "#include \"tinyrpc/expected.hpp\"");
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

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_GENERATOR_HPP
