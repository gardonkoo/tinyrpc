// Reflection over the real dispatch path: the catalogue is what the application says
// about itself, the handler is an ordinary service, and every answer is bounded.
#include "tinyrpc/rpc/reflection.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/config/json.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::make_reflection_handler;
using tinyrpc::rpc::MethodShape;
using tinyrpc::rpc::ReflectedMethod;
using tinyrpc::rpc::ReflectedService;
using tinyrpc::rpc::reflection_enabled;
using tinyrpc::rpc::ReflectionCatalog;
using tinyrpc::rpc::RpcServer;

ReflectedMethod make_method(std::string name, MethodShape shape = MethodShape::Unary) {
    ReflectedMethod method;
    method.name = std::move(name);
    method.shape = shape;
    method.idempotent = true;
    method.request_type = "demo.EchoRequest";
    method.response_type = "demo.EchoResponse";
    method.metadata_tags = {"traceparent"};
    return method;
}

std::string as_text(const Buffer& buffer) {
    return std::string(reinterpret_cast<const char*>(buffer.data()), buffer.size());
}

Buffer request_of(std::string_view json) {
    Buffer buffer;
    buffer.append(json);
    return buffer;
}

// The handler is what a server would register, so calling it directly is the same path
// minus the socket.
Expected<Buffer> ask(const RpcServer::Handler& handler, std::string_view method,
                     std::string_view json = {}) {
    Buffer payload = request_of(json);
    return handler(method, payload.view());
}

TEST(ReflectionTest, ListsWhatTheApplicationPublished) {
    auto catalog = std::make_shared<ReflectionCatalog>();
    ASSERT_TRUE(catalog->publish(ReflectedService{"demo.Beta", {make_method("Run")}}).has_value());
    ASSERT_TRUE(
        catalog->publish(ReflectedService{"demo.Alpha", {make_method("Echo")}}).has_value());
    const RpcServer::Handler handler = make_reflection_handler(catalog);
    ASSERT_TRUE(handler != nullptr);

    const Expected<Buffer> answer = ask(handler, "ListServices");
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    const std::string text = as_text(answer.value());
    // Sorted, so two servers with the same table answer the same document.
    EXPECT_LT(text.find("demo.Alpha"), text.find("demo.Beta"));
    EXPECT_NE(text.find("\"count\":2"), std::string::npos) << text;
}

TEST(ReflectionTest, DescribesOneMethodAndRefusesWhatItDoesNotKnow) {
    auto catalog = std::make_shared<ReflectionCatalog>();
    ASSERT_TRUE(catalog
                    ->publish(ReflectedService{"demo.Echo",
                                               {make_method("Echo", MethodShape::ServerStreaming)}})
                    .has_value());
    const RpcServer::Handler handler = make_reflection_handler(catalog);

    const Expected<Buffer> methods = ask(handler, "ListMethods", R"({"service":"demo.Echo"})");
    ASSERT_TRUE(methods.has_value());
    EXPECT_NE(as_text(methods.value()).find("Echo"), std::string::npos);

    const Expected<Buffer> described =
        ask(handler, "Describe", R"({"service":"demo.Echo","method":"Echo"})");
    ASSERT_TRUE(described.has_value());
    const std::string text = as_text(described.value());
    EXPECT_NE(text.find("server_streaming"), std::string::npos) << text;
    EXPECT_NE(text.find("demo.EchoRequest"), std::string::npos) << text;

    // A service or method the catalogue does not have is a miss, not an empty answer: the
    // caller is asking about something that is not there.
    EXPECT_EQ(ask(handler, "ListMethods", R"({"service":"demo.Missing"})").error(),
              ErrorCode::SERVICE_NOT_FOUND);
    EXPECT_EQ(ask(handler, "Describe", R"({"service":"demo.Echo","method":"Nope"})").error(),
              ErrorCode::METHOD_NOT_FOUND);
    // And a request that is not the document the method expects is refused before it is used.
    EXPECT_EQ(ask(handler, "Describe", "{}").error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(ask(handler, "ListMethods", "not json").error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(ReflectionTest, TruncatesRatherThanAllocatingWithoutBound) {
    auto catalog = std::make_shared<ReflectionCatalog>();
    ReflectedService big{"demo.Big", {}};
    const std::string long_name(120, 'm');
    for (std::size_t index = 0; index < tinyrpc::REFLECTION_MAX_METHODS; ++index) {
        big.methods.push_back(make_method(long_name + std::to_string(index)));
    }
    ASSERT_TRUE(catalog->publish(std::move(big)).has_value());
    const RpcServer::Handler handler = make_reflection_handler(catalog);

    const Expected<Buffer> answer = ask(handler, "ListMethods", R"({"service":"demo.Big"})");
    ASSERT_TRUE(answer.has_value());
    EXPECT_LE(answer.value().size(), tinyrpc::REFLECTION_MAX_RESPONSE_BYTES);
    EXPECT_NE(as_text(answer.value()).find("\"truncated\":true"), std::string::npos);
}

TEST(ReflectionTest, TheCatalogueItselfIsBounded) {
    auto catalog = std::make_shared<ReflectionCatalog>();
    ASSERT_TRUE(catalog->publish(ReflectedService{"demo.Echo", {}}).has_value());
    // A second service with the same name is a duplicate, not a silent replacement.
    EXPECT_EQ(catalog->publish(ReflectedService{"demo.Echo", {}}).error(),
              ErrorCode::ALREADY_EXISTS);
    EXPECT_EQ(catalog->publish(ReflectedService{"", {}}).error(), ErrorCode::INVALID_ARGUMENT);

    ReflectedService too_many{"demo.TooMany", {}};
    for (std::size_t index = 0; index <= tinyrpc::REFLECTION_MAX_METHODS; ++index) {
        too_many.methods.push_back(make_method("m" + std::to_string(index)));
    }
    EXPECT_EQ(catalog->publish(std::move(too_many)).error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(ReflectionTest, IsOffUnlessTheBuildCarriesIt) {
    auto catalog = std::make_shared<ReflectionCatalog>();
    ASSERT_TRUE(catalog->publish(ReflectedService{"demo.Echo", {}}).has_value());
    const RpcServer::Handler handler = make_reflection_handler(catalog);
    if (reflection_enabled()) {
        EXPECT_TRUE(handler != nullptr);
    } else {
        // The switch is the absence of a handler: a server that does not carry reflection
        // registers nothing, so it answers like a server that predates it.
        EXPECT_TRUE(handler == nullptr);
    }
}

}  // namespace
