#ifndef TINYRPC_RPC_REFLECTION_HPP
#define TINYRPC_RPC_REFLECTION_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/config/json.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

// The four shapes a method can have. They are the four the IDL already generates, so a
// descriptor here is a description of something that exists rather than a new axis.
enum class MethodShape : std::uint8_t {
    Unary,
    ServerStreaming,
    ClientStreaming,
    Bidirectional,
};

// One method as the server is willing to describe it. Nothing in this struct is inferred:
// the handler table of an RpcServer is per service, not per method, so what a method does
// is knowledge only the application has -- it registers it here.
struct ReflectedMethod {
    std::string name;
    MethodShape shape = MethodShape::Unary;
    bool idempotent = false;
    std::string request_type;
    std::string response_type;
    std::vector<std::string> metadata_tags;
};

struct ReflectedService {
    std::string name;
    std::vector<ReflectedMethod> methods;
};

// What a server is willing to say about itself. Bounded at publish time rather than at
// answer time, because an introspection endpoint that can be made to allocate without
// bound is a denial of service with extra steps.
class ReflectionCatalog {
public:
    Expected<void> publish(ReflectedService service) {
        if (service.name.empty() || service.name.size() > RPC_MAX_SERVICE_NAME_LENGTH) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (service.methods.size() > REFLECTION_MAX_METHODS) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        for (const ReflectedMethod& method : service.methods) {
            if (method.name.empty() || method.name.size() > RPC_MAX_METHOD_NAME_LENGTH) {
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (services_.size() >= REFLECTION_MAX_SERVICES) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        for (const ReflectedService& known : services_) {
            if (known.name == service.name) {
                return ErrorCode::ALREADY_EXISTS;
            }
        }
        services_.push_back(std::move(service));
        std::sort(services_.begin(), services_.end(),
                  [](const ReflectedService& left, const ReflectedService& right) {
                      return left.name < right.name;
                  });
        for (ReflectedService& known : services_) {
            std::sort(known.methods.begin(), known.methods.end(),
                      [](const ReflectedMethod& left, const ReflectedMethod& right) {
                          return left.name < right.name;
                      });
        }
        return make_ok();
    }

    std::vector<ReflectedService> services() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return services_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<ReflectedService> services_;
};

// True when this build carries reflection. With the option off, the service is simply
// not registered: a client cannot tell "off" from "older server" and does not need to.
inline constexpr bool reflection_enabled() noexcept {
#if defined(TINYRPC_ENABLE_REFLECTION) && TINYRPC_ENABLE_REFLECTION
    return true;
#else
    return false;
#endif
}

namespace detail {

constexpr std::string_view kReflectionService = "tinyrpc.reflection";

// Answers are JSON: an introspection endpoint is read by operators and by tools that are
// written once, so a document that a human can read without the IDL is worth more than a
// compact encoding nobody can decode by hand.
class JsonWriter {
public:
    void open_object() { text_.push_back('{'); }
    void close_object() { text_.push_back('}'); }
    void open_array() { text_.push_back('['); }
    void close_array() { text_.push_back(']'); }
    void comma() { text_.push_back(','); }
    void key(std::string_view name) {
        escape(name);
        text_.push_back(':');
    }
    void string(std::string_view value) { escape(value); }
    void boolean(bool value) { text_.append(value ? "true" : "false"); }
    void number(std::size_t value) { text_.append(std::to_string(value)); }

    const std::string& text() const noexcept { return text_; }
    std::size_t size() const noexcept { return text_.size(); }

private:
    void escape(std::string_view value) {
        text_.push_back('"');
        for (const char character : value) {
            if (character == '"' || character == '\\') {
                text_.push_back('\\');
                text_.push_back(character);
                continue;
            }
            if (character == '\n') {
                text_.append("\\n");
                continue;
            }
            text_.push_back(character);
        }
        text_.push_back('"');
    }

    std::string text_;
};

inline bool parse_request(BufferView request, config::JsonValue& parsed) {
    const std::string_view text(reinterpret_cast<const char*>(request.data()), request.size());
    const Expected<config::JsonValue> document = config::JsonParser::parse(text);
    if (!document) {
        return false;
    }
    parsed = document.value();
    return true;
}

inline std::string_view field(const config::JsonValue& request, std::string_view name) {
    const config::JsonValue* found = request.find(name);
    if (found == nullptr) {
        return std::string_view{};
    }
    return found->as_string().value_or(std::string_view{});
}

inline const char* shape_name(MethodShape shape) noexcept {
    switch (shape) {
        case MethodShape::ServerStreaming:
            return "server_streaming";
        case MethodShape::ClientStreaming:
            return "client_streaming";
        case MethodShape::Bidirectional:
            return "bidi_streaming";
        case MethodShape::Unary:
        default:
            return "unary";
    }
}

inline void write_method(JsonWriter& writer, const ReflectedMethod& method) {
    writer.open_object();
    writer.key("name");
    writer.string(method.name);
    writer.comma();
    writer.key("shape");
    writer.string(shape_name(method.shape));
    writer.comma();
    writer.key("idempotent");
    writer.boolean(method.idempotent);
    if (!method.request_type.empty()) {
        writer.comma();
        writer.key("request_type");
        writer.string(method.request_type);
    }
    if (!method.response_type.empty()) {
        writer.comma();
        writer.key("response_type");
        writer.string(method.response_type);
    }
    if (!method.metadata_tags.empty()) {
        writer.comma();
        writer.key("metadata_tags");
        writer.open_array();
        for (std::size_t index = 0; index < method.metadata_tags.size(); ++index) {
            if (index != 0) {
                writer.comma();
            }
            writer.string(method.metadata_tags[index]);
        }
        writer.close_array();
    }
    writer.close_object();
}

inline Expected<Buffer> list_services(const ReflectionCatalog& catalog) {
    JsonWriter writer;
    writer.open_object();
    writer.key("services");
    writer.open_array();
    const std::vector<ReflectedService> services = catalog.services();
    std::size_t written = 0;
    for (const ReflectedService& service : services) {
        // The cap is checked against the answer being built, so a table that fits the
        // catalogue but not the byte budget is reported as truncated instead of being
        // trimmed without a word.
        if (written != 0 &&
            writer.size() + service.name.size() + 32 > REFLECTION_MAX_RESPONSE_BYTES) {
            writer.comma();
            writer.key("truncated");
            writer.boolean(true);
            break;
        }
        if (written != 0) {
            writer.comma();
        }
        writer.string(service.name);
        ++written;
    }
    writer.close_array();
    writer.comma();
    writer.key("count");
    writer.number(written);
    writer.close_object();
    Buffer answer;
    answer.append(writer.text());
    return answer;
}

inline Expected<Buffer> list_methods(const ReflectionCatalog& catalog,
                                     const config::JsonValue& request) {
    const std::string_view wanted = field(request, "service");
    if (wanted.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const std::vector<ReflectedService> services = catalog.services();
    const ReflectedService* found = nullptr;
    for (const ReflectedService& service : services) {
        if (service.name == wanted) {
            found = &service;
            break;
        }
    }
    if (found == nullptr) {
        return ErrorCode::SERVICE_NOT_FOUND;
    }
    JsonWriter writer;
    writer.open_object();
    writer.key("service");
    writer.string(found->name);
    writer.comma();
    writer.key("methods");
    writer.open_array();
    std::size_t written = 0;
    for (const ReflectedMethod& method : found->methods) {
        if (written != 0) {
            writer.comma();
        }
        if (writer.size() + method.name.size() + 32 > REFLECTION_MAX_RESPONSE_BYTES) {
            writer.close_array();
            writer.comma();
            writer.key("truncated");
            writer.boolean(true);
            writer.close_object();
            Buffer answer;
            answer.append(writer.text());
            return answer;
        }
        writer.string(method.name);
        ++written;
    }
    writer.close_array();
    writer.comma();
    writer.key("count");
    writer.number(written);
    writer.close_object();
    Buffer answer;
    answer.append(writer.text());
    return answer;
}

inline Expected<Buffer> describe(const ReflectionCatalog& catalog,
                                 const config::JsonValue& request) {
    const std::string_view service_name = field(request, "service");
    const std::string_view method_name = field(request, "method");
    if (service_name.empty() || method_name.empty()) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    const std::vector<ReflectedService> services = catalog.services();
    const ReflectedService* service = nullptr;
    for (const ReflectedService& known : services) {
        if (known.name == service_name) {
            service = &known;
            break;
        }
    }
    if (service == nullptr) {
        return ErrorCode::SERVICE_NOT_FOUND;
    }
    const ReflectedMethod* method = nullptr;
    for (const ReflectedMethod& known : service->methods) {
        if (known.name == method_name) {
            method = &known;
            break;
        }
    }
    if (method == nullptr) {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    JsonWriter writer;
    writer.open_object();
    writer.key("service");
    writer.string(service->name);
    writer.comma();
    writer.key("method");
    write_method(writer, *method);
    writer.close_object();
    Buffer answer;
    answer.append(writer.text());
    return answer;
}

inline Expected<Buffer> answer(const ReflectionCatalog& catalog, std::string_view method,
                               BufferView request) {
    config::JsonValue parsed;
    if (method == "ListServices") {
        return list_services(catalog);
    }
    if (!parse_request(request, parsed)) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (method == "ListMethods") {
        return list_methods(catalog, parsed);
    }
    if (method == "Describe") {
        return describe(catalog, parsed);
    }
    return ErrorCode::METHOD_NOT_FOUND;
}

}  // namespace detail

// The handler to register under `tinyrpc.reflection`. Null when the build does not carry
// reflection, which is how the option stays a link-time decision instead of a branch in
// every call path.
inline RpcServer::Handler make_reflection_handler(
    std::shared_ptr<const ReflectionCatalog> catalog) {
    if (!reflection_enabled() || catalog == nullptr) {
        return RpcServer::Handler{};
    }
    return [catalog = std::move(catalog)](std::string_view method,
                                          BufferView request) -> Expected<Buffer> {
        return detail::answer(*catalog, method, request);
    };
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_REFLECTION_HPP
