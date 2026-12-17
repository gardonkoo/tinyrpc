// The IDL half of streaming: `stream` on either side of a signature, and the stubs idlc
// emits for it. The generated code is exercised end to end in
// idl_stream_generated_test.cpp; this file stays on the parser and the generator output so
// a failure says which half broke.
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/internal/generator.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::idl::MethodDescriptor;
using tinyrpc::idl::Schema;
using tinyrpc::idl::ServiceDescriptor;
using ::tinyrpc::idl::internal::GeneratorOptions;
using ::tinyrpc::idl::internal::ServiceRole;

const char* const kAllFourKinds = R"(
package demo.kinds;

message Line {
    required string text = 1;
}

service Chat {
    rpc Once(Line) returns (Line);
    rpc Both(stream Line) returns (stream Line);
    rpc Upload(stream Line) returns (Line);
    rpc Feed(Line) returns (stream Line);
}
)";

std::string generate(const Schema& schema, ::tinyrpc::idl::internal::ServiceRole role) {
    ::tinyrpc::idl::internal::GeneratorOptions options;
    options.namespace_name = "demo::kinds";
    options.header_guard = role == ::tinyrpc::idl::internal::ServiceRole::Client
                               ? "KINDS_CLIENT_HPP_"
                               : "KINDS_SERVER_HPP_";
    options.source_name = "kinds.idl";
    options.include_name = "kinds.idl.hpp";
    const Expected<std::string> header =
        ::tinyrpc::idl::internal::generate_service_header(schema, options, role);
    return header.has_value() ? header.value() : std::string("<generation failed>");
}

// The four kinds are one parse rule: an optional `stream` before each type. Reading the
// flags back is what proves the rule produced the right combination and not just accepted
// the syntax.
TEST(IdlStreamTest, ParsesEveryKindOfSignature) {
    Schema schema;
    const Expected<void> parsed = tinyrpc::idl::parse_idl(kAllFourKinds, schema);
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));

    const ServiceDescriptor* service = schema.service_at(0);
    ASSERT_NE(service, nullptr);

    const MethodDescriptor* once = service->find_method("Once");
    ASSERT_NE(once, nullptr);
    EXPECT_FALSE(once->client_streaming);
    EXPECT_FALSE(once->server_streaming);
    EXPECT_FALSE(once->streaming());

    const MethodDescriptor* both = service->find_method("Both");
    ASSERT_NE(both, nullptr);
    EXPECT_TRUE(both->client_streaming);
    EXPECT_TRUE(both->server_streaming);

    const MethodDescriptor* upload = service->find_method("Upload");
    ASSERT_NE(upload, nullptr);
    EXPECT_TRUE(upload->client_streaming);
    EXPECT_FALSE(upload->server_streaming);

    const MethodDescriptor* feed = service->find_method("Feed");
    ASSERT_NE(feed, nullptr);
    EXPECT_FALSE(feed->client_streaming);
    EXPECT_TRUE(feed->server_streaming);
}

// `stream` is a modifier, never a type: the side it modifies is a message name, and a
// signature that puts the keyword there with nothing after it is a syntax error rather
// than a method of a type nobody declared.
TEST(IdlStreamTest, RefusesAStreamWithNoType) {
    Schema schema;
    const Expected<void> parsed = tinyrpc::idl::parse_idl(
        "message M { required int32 v = 1; }\n"
        "service S {\n"
        "    rpc Broken(stream) returns (M);\n"
        "}\n",
        schema);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error(), ErrorCode::IDL_SYNTAX_ERROR);
}

TEST(IdlStreamTest, ClientStubCarriesOpenSendAndReceive) {
    Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(kAllFourKinds, schema).has_value());
    const std::string client = generate(schema, ::tinyrpc::idl::internal::ServiceRole::Client);

    EXPECT_NE(client.find("using OpenStream = std::function<"), std::string::npos);
    EXPECT_NE(client.find("tinyrpc::idl::MessageStream>> open_Both("), std::string::npos);
    EXPECT_NE(client.find("send_Both(tinyrpc::idl::MessageStream& stream"), std::string::npos);
    EXPECT_NE(client.find("recv_Both(tinyrpc::idl::MessageStream& stream"), std::string::npos);
    // A unary request rides with the open, so Upload takes no first message and Feed does.
    EXPECT_NE(client.find("tinyrpc::idl::MessageStream>> open_Upload() const {"),
              std::string::npos);
    EXPECT_NE(client.find("tinyrpc::idl::MessageStream>> open_Feed("), std::string::npos);
    // The unary path is untouched.
    EXPECT_NE(client.find("tinyrpc::Expected<Line> Once(const Line& request) const"),
              std::string::npos);
}

TEST(IdlStreamTest, ServerStubDispatchesAndRegistersStreams) {
    Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(kAllFourKinds, schema).has_value());
    const std::string server = generate(schema, ::tinyrpc::idl::internal::ServiceRole::Server);

    // The interface takes the bytes stream, so a handler of any kind is one virtual.
    EXPECT_NE(server.find("virtual tinyrpc::Expected<void> Both("), std::string::npos);
    EXPECT_NE(server.find("tinyrpc::idl::MessageStream& stream) = 0;"), std::string::npos);
    EXPECT_NE(server.find("void dispatch_stream("), std::string::npos);
    // Registration is a template, which is what keeps rpc_server.hpp out of generated code.
    EXPECT_NE(server.find("template <typename Server>"), std::string::npos);
    EXPECT_NE(server.find("register_with(Server& server) const"), std::string::npos);
    // A service that both answers and streams is registered in one call, so the caller
    // cannot half-register it.
    EXPECT_NE(server.find("register_mixed_service(std::string(service_name())"), std::string::npos);
    // Unary methods still go through dispatch().
    EXPECT_NE(server.find("tinyrpc::Expected<tinyrpc::Buffer> dispatch("), std::string::npos);
    EXPECT_NE(server.find("service_.Once(decoded)"), std::string::npos);
}

// A service with no streaming method must generate exactly what it generated before: no
// OpenStream alias, no dispatcher for streams, no message stream include.
TEST(IdlStreamTest, UnaryOnlyServiceIsUnchanged) {
    Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl("message M { required int32 v = 1; }\n"
                                        "service S { rpc Call(M) returns (M); }\n",
                                        schema)
                    .has_value());

    const std::string client = generate(schema, ::tinyrpc::idl::internal::ServiceRole::Client);
    EXPECT_EQ(client.find("OpenStream"), std::string::npos);
    EXPECT_EQ(client.find("MessageStream"), std::string::npos);

    const std::string server = generate(schema, ::tinyrpc::idl::internal::ServiceRole::Server);
    EXPECT_EQ(server.find("dispatch_stream"), std::string::npos);
    EXPECT_EQ(server.find("register_mixed_service"), std::string::npos);
}

}  // namespace
