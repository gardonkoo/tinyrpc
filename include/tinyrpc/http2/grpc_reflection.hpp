#ifndef TINYRPC_HTTP2_GRPC_REFLECTION_HPP
#define TINYRPC_HTTP2_GRPC_REFLECTION_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http2 {

// `grpc.reflection.v1alpha.ServerReflection`, the protocol half: the request a client sends, the
// response it reads, and nothing about where either answer comes from. `grpc_reflection_service`
// is the part that knows the endpoint's own service list and file descriptors.
//
// The service is bidirectional streaming on the wire, and this endpoint has no stream-shaped
// handler (#121). What it does have is enough for every client in practice: grpcurl and grpc-go
// both open a stream, send exactly one ServerReflectionRequest and close their side, so answering
// the one message and ending the stream is the same exchange they would get from a server that
// kept the stream open. A client that sends a second request on the same stream gets the first
// answer and an end of stream, which is what it would have to handle from a server that closed
// the stream anyway.
//
// The messages are written by hand for the same reason `google.rpc.Status` is: six fields, four
// wire types, no descriptor, no runtime.

// What the request asks for. `None` is a request that carried no query at all, which is a
// malformed request rather than a question with an empty answer.
enum class ReflectionQuery : std::uint8_t {
    None,
    FileByFilename,
    FileContainingSymbol,
    FileContainingExtension,
    AllExtensionNumbersOfType,
    ListServices,
};

// Both versions of the service, because both are in the wild: `v1alpha` is what grpcurl and
// grpc-go send unless told otherwise and `v1` is what the newer ones prefer. The messages are
// identical, so one handler answers both.
inline constexpr std::string_view GRPC_REFLECTION_V1ALPHA_PATH =
    "/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo";
inline constexpr std::string_view GRPC_REFLECTION_V1_PATH =
    "/grpc.reflection.v1.ServerReflection/ServerReflectionInfo";

// One `ServerReflectionRequest`. `argument` is the filename, the symbol or the type name,
// depending on `query`; `list_services` carries its `host` and nothing else. The extension query
// is kept as its two parts so the answer can name what was asked for even though this tree models
// no extensions.
struct ReflectionRequest {
    std::string host;
    ReflectionQuery query = ReflectionQuery::None;
    std::string argument;
    std::string extension_type;
    std::uint64_t extension_number = 0;
};

// One `ServerReflectionResponse`. `original_request` is the request's own bytes, echoed back: the
// protocol wants the answer to be attributable to the question, and copying the bytes says that
// without re-encoding a message this layer has already parsed.
struct ReflectionResponse {
    enum class Kind : std::uint8_t { FileDescriptors, ListServices, Error };

    std::string valid_host;
    std::string original_request;
    Kind kind = Kind::Error;
    // `FileDescriptorResponse.file_descriptor_proto`: serialized `FileDescriptorProto` messages,
    // exactly as the deployment registered them.
    std::vector<std::string> file_descriptor_proto;
    std::vector<std::string> services;
    // `ErrorResponse`, using the gRPC status codes: `NotFound` for a symbol or file this server
    // does not describe, `Unimplemented` for a query it has no data model for.
    int error_code = 0;
    std::string error_message;
};

// The bound on one answer, and on how much a request may make this layer hold. A descriptor set
// is the largest thing reflection sends and it is still a message, so the message budget of
// `GRPC_MESSAGE_LIMIT` is the ceiling; 1 MiB is far past any descriptor a service of this size
// produces and short enough that a client cannot ask one endpoint to build something it will not
// read.
inline constexpr std::size_t GRPC_REFLECTION_MAX_RESPONSE_BYTES = 1024U * 1024U;
inline constexpr std::size_t GRPC_REFLECTION_MAX_HOST = 256;
inline constexpr std::size_t GRPC_REFLECTION_MAX_ARGUMENT = 1024;

namespace reflection_detail {

// A cursor over a message body: every read is bounds checked against what is left, so a
// truncated field is an error at the read that overruns rather than a read of whatever follows.
struct Cursor {
    std::string_view bytes;
    std::size_t offset = 0;

    bool done() const noexcept { return offset >= bytes.size(); }
};

inline Expected<std::uint64_t> next_varint(Cursor& cursor) {
    const auto value = read_protobuf_varint(cursor.bytes, cursor.offset);
    return value;
}

inline Expected<std::pair<std::uint32_t, std::uint32_t>> next_tag(Cursor& cursor) {
    const auto key = next_varint(cursor);
    if (!key) {
        return key.error();
    }
    // Field numbers are 29 bits in protobuf, and a tag of 0 is not a field at all.
    if (key.value() == 0 || (key.value() >> 3U) > 0x1FFFFFFFU) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return std::make_pair(static_cast<std::uint32_t>(key.value() >> 3U),
                          static_cast<std::uint32_t>(key.value() & 0x07U));
}

inline Expected<std::string_view> next_length_delimited(Cursor& cursor) {
    const auto length = next_varint(cursor);
    if (!length) {
        return length.error();
    }
    if (length.value() > cursor.bytes.size() - cursor.offset) {
        return ErrorCode::TRUNCATED;
    }
    const std::string_view value =
        cursor.bytes.substr(cursor.offset, static_cast<std::size_t>(length.value()));
    cursor.offset += static_cast<std::size_t>(length.value());
    return value;
}

// Skips a field this build does not read. Wire types 3 and 4 are the group forms, which nothing
// in this protocol uses and which cannot be skipped by length, so they are refused rather than
// guessed at.
inline Expected<void> skip_field(Cursor& cursor, std::uint32_t wire_type) {
    switch (wire_type) {
        case 0: {
            const auto value = next_varint(cursor);
            if (!value) {
                return value.error();
            }
            return make_ok();
        }
        case 1:
            if (cursor.bytes.size() - cursor.offset < 8) {
                return ErrorCode::TRUNCATED;
            }
            cursor.offset += 8;
            return make_ok();
        case 2: {
            const auto value = next_length_delimited(cursor);
            if (!value) {
                return value.error();
            }
            return make_ok();
        }
        case 5:
            if (cursor.bytes.size() - cursor.offset < 4) {
                return ErrorCode::TRUNCATED;
            }
            cursor.offset += 4;
            return make_ok();
        default:
            return ErrorCode::INVALID_ARGUMENT;
    }
}

inline void append_key(std::string& out, std::uint32_t field, std::uint32_t wire_type) {
    append_protobuf_varint(out, (static_cast<std::uint64_t>(field) << 3U) | wire_type);
}

inline void append_string_field(std::string& out, std::uint32_t field, std::string_view value) {
    append_key(out, field, 2);
    append_protobuf_varint(out, value.size());
    out.append(value);
}

inline void append_varint_field(std::string& out, std::uint32_t field, std::uint64_t value) {
    append_key(out, field, 0);
    append_protobuf_varint(out, value);
}

inline bool fits(std::size_t bytes) noexcept {
    return bytes <= GRPC_REFLECTION_MAX_RESPONSE_BYTES;
}

// `FileDescriptorResponse`: field 1, repeated bytes. Each entry is one serialized
// `FileDescriptorProto`, copied out as the sender wrote it.
inline Expected<std::vector<std::string>> read_descriptor_entries(std::string_view body) {
    Cursor cursor{body, 0};
    std::vector<std::string> files;
    while (!cursor.done()) {
        const auto tag = next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        if (tag.value().first == 1 && tag.value().second == 2) {
            const auto entry = next_length_delimited(cursor);
            if (!entry) {
                return entry.error();
            }
            files.emplace_back(entry.value());
            continue;
        }
        const auto skipped = skip_field(cursor, tag.value().second);
        if (!skipped) {
            return skipped.error();
        }
    }
    return files;
}

// `ListServiceResponse`: field 1, repeated `ServiceResponse`, each of which is field 1, a name.
inline Expected<std::vector<std::string>> read_service_entries(std::string_view body) {
    Cursor cursor{body, 0};
    std::vector<std::string> services;
    while (!cursor.done()) {
        const auto tag = next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        if (tag.value().first != 1 || tag.value().second != 2) {
            const auto skipped = skip_field(cursor, tag.value().second);
            if (!skipped) {
                return skipped.error();
            }
            continue;
        }
        const auto entry = next_length_delimited(cursor);
        if (!entry) {
            return entry.error();
        }
        Cursor inner{entry.value(), 0};
        std::string name;
        while (!inner.done()) {
            const auto inner_tag = next_tag(inner);
            if (!inner_tag) {
                return inner_tag.error();
            }
            if (inner_tag.value().first == 1 && inner_tag.value().second == 2) {
                const auto text = next_length_delimited(inner);
                if (!text) {
                    return text.error();
                }
                name.assign(text.value());
                continue;
            }
            const auto skipped = skip_field(inner, inner_tag.value().second);
            if (!skipped) {
                return skipped.error();
            }
        }
        services.push_back(std::move(name));
    }
    return services;
}

// `ErrorResponse`: field 1 the code, field 2 the message.
inline Expected<std::pair<int, std::string>> read_error_response(std::string_view body) {
    Cursor cursor{body, 0};
    int code = 0;
    std::string message;
    while (!cursor.done()) {
        const auto tag = next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        if (tag.value().first == 1 && tag.value().second == 0) {
            const auto value = next_varint(cursor);
            if (!value) {
                return value.error();
            }
            code = static_cast<int>(value.value());
            continue;
        }
        if (tag.value().first == 2 && tag.value().second == 2) {
            const auto text = next_length_delimited(cursor);
            if (!text) {
                return text.error();
            }
            message.assign(text.value());
            continue;
        }
        const auto skipped = skip_field(cursor, tag.value().second);
        if (!skipped) {
            return skipped.error();
        }
    }
    return std::make_pair(code, message);
}

}  // namespace reflection_detail

// What a registered `FileDescriptorProto` says about itself, read out of its own bytes: the names
// it defines, qualified by its package, and the files it depends on.
//
// This is the whole reason reflection can work here without a protobuf runtime. A deployment
// already has the bytes -- `protoc --descriptor_set_out` wrote them -- and the fields this layer
// needs are three integers deep: `package` (2), `dependency` (3), `message_type` (4), `enum_type`
// (5), `service` (6), and inside each of those a `name` (1), with a service's methods under
// `method` (2). Nested types are not walked: a symbol a client asks for is one it saw in a
// descriptor, and the outer name is what every reflection client starts from.
struct FileDescriptorSummary {
    std::string package;
    std::vector<std::string> dependencies;
    // Fully qualified type, service and service-method names, in the order the file declares them.
    std::vector<std::string> symbols;
};

namespace reflection_detail {

// A file may declare this many names before it is refused: a descriptor that large is a generated
// registry rather than one service's schema, and indexing it would cost more than it answers.
inline constexpr std::size_t GRPC_REFLECTION_MAX_SYMBOLS_PER_FILE = 1024;

inline std::string qualify(std::string_view package, std::string_view name) {
    if (package.empty()) {
        return std::string(name);
    }
    std::string qualified(package);
    qualified.push_back('.');
    qualified.append(name);
    return qualified;
}

// The `name` (field 1) of a `DescriptorProto`/`EnumDescriptorProto`/`ServiceDescriptorProto`.
inline Expected<std::string> read_declared_name(std::string_view body) {
    Cursor cursor{body, 0};
    std::string name;
    while (!cursor.done()) {
        const auto tag = next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        if (tag.value().first == 1 && tag.value().second == 2) {
            const auto text = next_length_delimited(cursor);
            if (!text) {
                return text.error();
            }
            name.assign(text.value());
            continue;
        }
        const auto skipped = skip_field(cursor, tag.value().second);
        if (!skipped) {
            return skipped.error();
        }
    }
    return name;
}

// A `ServiceDescriptorProto`: the service's own name, then one qualified name per `method` (2),
// each of which is a `MethodDescriptorProto` whose name is field 1. A method is what a client asks
// `file_containing_symbol` for when it wants to call one by name, so it is indexed.
inline Expected<void> append_service_symbols(std::string_view body, std::string_view package,
                                             std::vector<std::string>& symbols) {
    Cursor cursor{body, 0};
    std::string service;
    std::vector<std::string> methods;
    while (!cursor.done()) {
        const auto tag = next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        if (tag.value().first == 1 && tag.value().second == 2) {
            const auto text = next_length_delimited(cursor);
            if (!text) {
                return text.error();
            }
            service.assign(text.value());
            continue;
        }
        if (tag.value().first == 2 && tag.value().second == 2) {
            const auto method = next_length_delimited(cursor);
            if (!method) {
                return method.error();
            }
            const auto name = read_declared_name(method.value());
            if (!name) {
                return name.error();
            }
            methods.push_back(name.value());
            continue;
        }
        const auto skipped = skip_field(cursor, tag.value().second);
        if (!skipped) {
            return skipped.error();
        }
    }
    const std::string qualified = qualify(package, service);
    symbols.push_back(qualified);
    for (const std::string& method : methods) {
        symbols.push_back(qualified + "." + method);
    }
    return make_ok();
}

}  // namespace reflection_detail

// Reads one `FileDescriptorProto` far enough to index it. The bytes are kept exactly as they
// arrived -- this only looks at them -- so the answer a client gets is the file the deployment
// generated, not a re-encoding of it.
inline Expected<FileDescriptorSummary> read_file_descriptor_summary(std::string_view body) {
    reflection_detail::Cursor cursor{body, 0};
    FileDescriptorSummary summary;
    std::vector<std::string_view> messages;
    std::vector<std::string_view> enums;
    std::vector<std::string_view> services;
    while (!cursor.done()) {
        const auto tag = reflection_detail::next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        const std::uint32_t field = tag.value().first;
        if (tag.value().second != 2) {
            const auto skipped = reflection_detail::skip_field(cursor, tag.value().second);
            if (!skipped) {
                return skipped.error();
            }
            continue;
        }
        const auto value = reflection_detail::next_length_delimited(cursor);
        if (!value) {
            return value.error();
        }
        switch (field) {
            case 2:
                summary.package.assign(value.value());
                break;
            case 3:
                summary.dependencies.emplace_back(value.value());
                break;
            case 4:
                messages.push_back(value.value());
                break;
            case 5:
                enums.push_back(value.value());
                break;
            case 6:
                services.push_back(value.value());
                break;
            default:
                break;
        }
    }
    summary.symbols.reserve(messages.size() + enums.size() + services.size() * 2U);
    for (const std::string_view message : messages) {
        const auto name = reflection_detail::read_declared_name(message);
        if (!name) {
            return name.error();
        }
        summary.symbols.push_back(reflection_detail::qualify(summary.package, name.value()));
    }
    for (const std::string_view enumeration : enums) {
        const auto name = reflection_detail::read_declared_name(enumeration);
        if (!name) {
            return name.error();
        }
        summary.symbols.push_back(reflection_detail::qualify(summary.package, name.value()));
    }
    for (const std::string_view service : services) {
        const auto appended =
            reflection_detail::append_service_symbols(service, summary.package, summary.symbols);
        if (!appended) {
            return appended.error();
        }
    }
    if (summary.symbols.size() > reflection_detail::GRPC_REFLECTION_MAX_SYMBOLS_PER_FILE) {
        return ErrorCode::RESOURCE_EXHAUSTED;
    }
    return summary;
}

// Reads one `ServerReflectionRequest`. A query set twice -- two members of the oneof -- is
// refused, because the protocol says at most one and a request that names two questions has no
// answer that addresses both. `host` is bounded, and a field this build does not know is skipped
// by its wire type so a newer client's extra field does not fail the call.
inline Expected<ReflectionRequest> parse_reflection_request(BufferView bytes) {
    reflection_detail::Cursor cursor{bytes.as_string_view(), 0};
    ReflectionRequest request;
    auto set_query = [&request](ReflectionQuery query) -> Expected<void> {
        if (request.query != ReflectionQuery::None) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        request.query = query;
        return make_ok();
    };
    while (!cursor.done()) {
        const auto tag = reflection_detail::next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        const std::uint32_t field = tag.value().first;
        const std::uint32_t wire_type = tag.value().second;
        // Every field this build reads is length delimited, so anything else is a field a newer
        // client sent and is skipped by its wire type rather than failing the call.
        if (wire_type != 2) {
            const auto skipped = reflection_detail::skip_field(cursor, wire_type);
            if (!skipped) {
                return skipped.error();
            }
            continue;
        }
        switch (field) {
            case 1: {  // host
                const auto value = reflection_detail::next_length_delimited(cursor);
                if (!value) {
                    return value.error();
                }
                if (value.value().size() > GRPC_REFLECTION_MAX_HOST) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                request.host.assign(value.value());
                break;
            }
            case 3:    // file_by_filename
            case 4:    // file_containing_symbol
            case 6: {  // all_extension_numbers_of_type
                const auto value = reflection_detail::next_length_delimited(cursor);
                if (!value) {
                    return value.error();
                }
                if (value.value().size() > GRPC_REFLECTION_MAX_ARGUMENT) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                ReflectionQuery query = ReflectionQuery::AllExtensionNumbersOfType;
                if (field == 3) {
                    query = ReflectionQuery::FileByFilename;
                } else if (field == 4) {
                    query = ReflectionQuery::FileContainingSymbol;
                }
                const auto set = set_query(query);
                if (!set) {
                    return set.error();
                }
                request.argument.assign(value.value());
                break;
            }
            case 5: {  // file_containing_extension
                const auto value = reflection_detail::next_length_delimited(cursor);
                if (!value) {
                    return value.error();
                }
                const auto set = set_query(ReflectionQuery::FileContainingExtension);
                if (!set) {
                    return set.error();
                }
                reflection_detail::Cursor inner{value.value(), 0};
                while (!inner.done()) {
                    const auto inner_tag = reflection_detail::next_tag(inner);
                    if (!inner_tag) {
                        return inner_tag.error();
                    }
                    if (inner_tag.value().first == 1 && inner_tag.value().second == 2) {
                        const auto name = reflection_detail::next_length_delimited(inner);
                        if (!name) {
                            return name.error();
                        }
                        if (name.value().size() > GRPC_REFLECTION_MAX_ARGUMENT) {
                            return ErrorCode::LIMIT_EXCEEDED;
                        }
                        request.extension_type.assign(name.value());
                        continue;
                    }
                    if (inner_tag.value().first == 2 && inner_tag.value().second == 0) {
                        const auto number = reflection_detail::next_varint(inner);
                        if (!number) {
                            return number.error();
                        }
                        request.extension_number = number.value();
                        continue;
                    }
                    const auto skipped =
                        reflection_detail::skip_field(inner, inner_tag.value().second);
                    if (!skipped) {
                        return skipped.error();
                    }
                }
                break;
            }
            case 7: {  // list_services
                const auto value = reflection_detail::next_length_delimited(cursor);
                if (!value) {
                    return value.error();
                }
                // The field is a string in the protocol but a query in practice: nothing reads
                // its value, and a client that fills it in is not asking a different question.
                if (value.value().size() > GRPC_REFLECTION_MAX_ARGUMENT) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                const auto set = set_query(ReflectionQuery::ListServices);
                if (!set) {
                    return set.error();
                }
                break;
            }
            default: {
                const auto skipped = reflection_detail::skip_field(cursor, wire_type);
                if (!skipped) {
                    return skipped.error();
                }
                break;
            }
        }
    }
    if (request.query == ReflectionQuery::None) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return request;
}

// Writes one `ServerReflectionResponse`. The answer is refused past
// GRPC_REFLECTION_MAX_RESPONSE_BYTES rather than truncated: half a `FileDescriptorProto` is not a
// smaller descriptor set, it is a message the client cannot parse.
inline Expected<std::string> encode_reflection_response(const ReflectionResponse& response) {
    std::string body;
    if (!response.valid_host.empty()) {
        reflection_detail::append_string_field(body, 1, response.valid_host);
    }
    if (!response.original_request.empty()) {
        reflection_detail::append_string_field(body, 2, response.original_request);
    }
    switch (response.kind) {
        case ReflectionResponse::Kind::ListServices: {
            std::string list;
            for (const std::string& service : response.services) {
                std::string entry;
                reflection_detail::append_string_field(entry, 1, service);
                reflection_detail::append_string_field(list, 1, entry);
            }
            reflection_detail::append_string_field(body, 6, list);
            break;
        }
        case ReflectionResponse::Kind::FileDescriptors: {
            std::string list;
            for (const std::string& proto : response.file_descriptor_proto) {
                reflection_detail::append_string_field(list, 1, proto);
            }
            reflection_detail::append_string_field(body, 4, list);
            break;
        }
        case ReflectionResponse::Kind::Error: {
            std::string error;
            reflection_detail::append_varint_field(error, 1,
                                                   static_cast<std::uint64_t>(response.error_code));
            if (!response.error_message.empty()) {
                reflection_detail::append_string_field(error, 2, response.error_message);
            }
            reflection_detail::append_string_field(body, 7, error);
            break;
        }
    }
    if (!reflection_detail::fits(body.size())) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    return body;
}

// The inverse, for a test that wants to read what the endpoint wrote and for a client in this
// tree that wants to ask a foreign server. Bounded by the same budget as the writer, and split
// by the oneof: an answer that carries two of them is a message no client can attribute, so it
// is refused rather than read as whichever arrived first.
inline Expected<ReflectionResponse> parse_reflection_response(BufferView bytes) {
    if (bytes.size() > GRPC_REFLECTION_MAX_RESPONSE_BYTES) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    reflection_detail::Cursor cursor{bytes.as_string_view(), 0};
    ReflectionResponse response;
    bool answered = false;
    while (!cursor.done()) {
        const auto tag = reflection_detail::next_tag(cursor);
        if (!tag) {
            return tag.error();
        }
        const std::uint32_t field = tag.value().first;
        if (tag.value().second != 2) {
            const auto skipped = reflection_detail::skip_field(cursor, tag.value().second);
            if (!skipped) {
                return skipped.error();
            }
            continue;
        }
        const auto body = reflection_detail::next_length_delimited(cursor);
        if (!body) {
            return body.error();
        }
        if (field == 1) {
            response.valid_host.assign(body.value());
            continue;
        }
        if (field == 2) {
            response.original_request.assign(body.value());
            continue;
        }
        if (field != 4 && field != 6 && field != 7) {
            continue;
        }
        if (answered) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        answered = true;
        if (field == 4) {
            response.kind = ReflectionResponse::Kind::FileDescriptors;
            const auto files = reflection_detail::read_descriptor_entries(body.value());
            if (!files) {
                return files.error();
            }
            response.file_descriptor_proto = files.value();
            continue;
        }
        if (field == 6) {
            response.kind = ReflectionResponse::Kind::ListServices;
            const auto services = reflection_detail::read_service_entries(body.value());
            if (!services) {
                return services.error();
            }
            response.services = services.value();
            continue;
        }
        response.kind = ReflectionResponse::Kind::Error;
        const auto error = reflection_detail::read_error_response(body.value());
        if (!error) {
            return error.error();
        }
        response.error_code = error.value().first;
        response.error_message = error.value().second;
    }
    if (!answered) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return response;
}

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_GRPC_REFLECTION_HPP
