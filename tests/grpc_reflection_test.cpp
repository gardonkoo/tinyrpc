// The messages of `grpc.reflection.v1alpha.ServerReflection`, without a socket and without a
// protobuf runtime: what a client can send, what this layer writes back, and the bytes either
// one is on the wire.
//
// The cases that matter are the ones a hand-written codec gets wrong: a field number read from
// the wrong place, a length trusted without a bound, two members of a oneof accepted at once, and
// an answer truncated instead of refused. The last four run a real endpoint, because the service
// list is a claim about what the endpoint answers rather than about a string this file built.
#include "test_socket_compat.hpp"  // IWYU pragma: keep

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_reflection.hpp"
#include "tinyrpc/http2/grpc_reflection_service.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReflection;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::Http2Server;
using tinyrpc::http2::ReflectionQuery;
using tinyrpc::http2::ReflectionRequest;
using tinyrpc::http2::ReflectionResponse;

BufferView view_of(const std::string& text) {
    return BufferView(std::string_view(text));
}

// Field 1 of a `ServerReflectionRequest` is `host`; field 4 is `file_containing_symbol`; field 7
// is `list_services`, whose value is a string no one reads.
std::string list_services_request() {
    return std::string("\x3A\x00", 2);
}

std::string symbol_request(std::string_view symbol) {
    std::string out("\x22", 1);  // field 4, wire type 2
    out.push_back(static_cast<char>(symbol.size()));
    out.append(symbol);
    return out;
}

TEST(ReflectionCodecTest, ReadsTheThreeQueriesItAnswers) {
    const auto listed = tinyrpc::http2::parse_reflection_request(view_of(list_services_request()));
    ASSERT_TRUE(listed.has_value());
    EXPECT_EQ(listed.value().query, ReflectionQuery::ListServices);
    EXPECT_TRUE(listed.value().argument.empty());

    const auto symbol = tinyrpc::http2::parse_reflection_request(view_of(symbol_request("a.B")));
    ASSERT_TRUE(symbol.has_value());
    EXPECT_EQ(symbol.value().query, ReflectionQuery::FileContainingSymbol);
    EXPECT_EQ(symbol.value().argument, "a.B");

    // field 3, file_by_filename
    const auto file =
        tinyrpc::http2::parse_reflection_request(view_of(std::string("\x1A\x05x.pro", 7)));
    ASSERT_TRUE(file.has_value());
    EXPECT_EQ(file.value().query, ReflectionQuery::FileByFilename);
    EXPECT_EQ(file.value().argument, "x.pro");
}

TEST(ReflectionCodecTest, KeepsTheHostAndTheExtensionQueryApart) {
    // host = "h", then file_containing_extension{containing_type: "a.B", extension_number: 7}
    std::string extension("\x0A\x01h", 3);
    std::string inner("\x0A\x03", 2);
    inner.append("a.B");
    inner.append("\x10\x07", 2);
    extension.append("\x2A", 1);
    extension.push_back(static_cast<char>(inner.size()));
    extension.append(inner);

    const auto request = tinyrpc::http2::parse_reflection_request(view_of(extension));
    ASSERT_TRUE(request.has_value());
    EXPECT_EQ(request.value().host, "h");
    EXPECT_EQ(request.value().query, ReflectionQuery::FileContainingExtension);
    EXPECT_EQ(request.value().extension_type, "a.B");
    EXPECT_EQ(request.value().extension_number, 7U);
}

TEST(ReflectionCodecTest, RefusesARequestThatAsksTwoQuestionsAtOnce) {
    std::string both = list_services_request();
    both.append("\x22\x03", 2);  // field 4, three bytes to follow -- written apart, since "\x03a"
    both.append("a.B");          // would be read as one hex escape
    EXPECT_EQ(tinyrpc::http2::parse_reflection_request(view_of(both)).error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(ReflectionCodecTest, RefusesARequestWithNoQueryAtAll) {
    // Only a host: nothing was asked, so there is nothing to answer.
    EXPECT_EQ(
        tinyrpc::http2::parse_reflection_request(view_of(std::string("\x0A\x01h", 3))).error(),
        ErrorCode::INVALID_ARGUMENT);
}

TEST(ReflectionCodecTest, RefusesATruncatedOrOversizedRequest) {
    std::string short_body("\x22\x05", 2);
    short_body.append("a");
    EXPECT_EQ(tinyrpc::http2::parse_reflection_request(view_of(short_body)).error(),
              ErrorCode::TRUNCATED);
    std::string too_long("\x22", 1);
    tinyrpc::http2::append_protobuf_varint(too_long,
                                           tinyrpc::http2::GRPC_REFLECTION_MAX_ARGUMENT + 1);
    too_long.append(tinyrpc::http2::GRPC_REFLECTION_MAX_ARGUMENT + 1, 'a');
    EXPECT_EQ(tinyrpc::http2::parse_reflection_request(view_of(too_long)).error(),
              ErrorCode::LIMIT_EXCEEDED);
    // A varint that never terminates: ten continuation bytes is more than a 64 bit field takes.
    EXPECT_EQ(tinyrpc::http2::parse_reflection_request(view_of(std::string(12, '\x80'))).error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(ReflectionCodecTest, SkipsAFieldItDoesNotKnow) {
    // field 15, wire type 0, value 1 -- a client from a newer protocol revision.
    std::string request = list_services_request();
    request.append("\x78\x01", 2);
    const auto parsed = tinyrpc::http2::parse_reflection_request(view_of(request));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().query, ReflectionQuery::ListServices);
}

TEST(ReflectionCodecTest, WritesTheServiceListTheProtocolDescribes) {
    ReflectionResponse response;
    response.original_request = list_services_request();
    response.kind = ReflectionResponse::Kind::ListServices;
    response.services = {"a.B", "c.D"};
    const auto encoded = tinyrpc::http2::encode_reflection_response(response);
    ASSERT_TRUE(encoded.has_value());

    // field 6, then a ListServiceResponse of two ServiceResponse{name}.
    std::string expected("\x32", 1);
    std::string list;
    for (const std::string_view name : {std::string_view("a.B"), std::string_view("c.D")}) {
        std::string entry("\x0A", 1);
        entry.push_back(static_cast<char>(name.size()));
        entry.append(name);
        list.append("\x0A", 1);
        list.push_back(static_cast<char>(entry.size()));
        list.append(entry);
    }
    expected.push_back(static_cast<char>(list.size()));
    expected.append(list);
    // The echoed request comes first, at field 2.
    std::string echoed("\x12", 1);
    echoed.push_back(static_cast<char>(response.original_request.size()));
    echoed.append(response.original_request);
    EXPECT_EQ(encoded.value(), echoed + expected);

    const auto read = tinyrpc::http2::parse_reflection_response(view_of(encoded.value()));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::ListServices);
    ASSERT_EQ(read.value().services.size(), 2U);
    EXPECT_EQ(read.value().services[0], "a.B");
    EXPECT_EQ(read.value().services[1], "c.D");
    EXPECT_EQ(read.value().original_request, response.original_request);
}

TEST(ReflectionCodecTest, WritesAFileDescriptorResponseAsOpaqueBytes) {
    ReflectionResponse response;
    response.kind = ReflectionResponse::Kind::FileDescriptors;
    const std::string descriptor = std::string("\x0A\x01", 2) + "f";
    response.file_descriptor_proto = {descriptor};
    const auto encoded = tinyrpc::http2::encode_reflection_response(response);
    ASSERT_TRUE(encoded.has_value());
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(encoded.value()));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::FileDescriptors);
    ASSERT_EQ(read.value().file_descriptor_proto.size(), 1U);
    EXPECT_EQ(read.value().file_descriptor_proto[0], descriptor);
}

TEST(ReflectionCodecTest, WritesAnErrorResponseWithItsCode) {
    ReflectionResponse response;
    response.kind = ReflectionResponse::Kind::Error;
    response.error_code = 5;  // NOT_FOUND
    response.error_message = "no such symbol";
    const auto encoded = tinyrpc::http2::encode_reflection_response(response);
    ASSERT_TRUE(encoded.has_value());
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(encoded.value()));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::Error);
    EXPECT_EQ(read.value().error_code, 5);
    EXPECT_EQ(read.value().error_message, "no such symbol");
}

TEST(ReflectionCodecTest, RefusesAnAnswerPastTheBudget) {
    ReflectionResponse response;
    response.kind = ReflectionResponse::Kind::FileDescriptors;
    response.file_descriptor_proto = {
        std::string(tinyrpc::http2::GRPC_REFLECTION_MAX_RESPONSE_BYTES, 'x')};
    // A descriptor set past the budget is refused rather than trimmed: half a
    // FileDescriptorProto is a message the client cannot parse, not a smaller one.
    EXPECT_EQ(tinyrpc::http2::encode_reflection_response(response).error(),
              ErrorCode::LIMIT_EXCEEDED);
}

TEST(ReflectionCodecTest, RefusesAnAnswerWithTwoOneofMembers) {
    // field 6 (services) then field 7 (error): the message has one oneof, so this is not a reply.
    const std::string body("\x32\x00\x3A\x00", 4);
    EXPECT_EQ(tinyrpc::http2::parse_reflection_response(view_of(body)).error(),
              ErrorCode::INVALID_ARGUMENT);
}

// The service list is what the endpoint can serve, so the cases below are about where that list
// comes from: the route table, a deployment's explicit additions, and what neither of them
// implies.
class ReflectionServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
        server_->route("/tinyrpc.Echo/Once", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.message = "ok";
            return reply;
        });
        server_->route("/tinyrpc.Echo/Twice", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.message = "ok";
            return reply;
        });
        // A plain route next to the gRPC ones, which is not a service and must not be listed.
        server_->route("/healthz", [](const GrpcRequest&) { return GrpcReply{}; });
        reflection_ = std::make_unique<GrpcReflection>();
        // Both set before the endpoint starts: a table the deployment writes and a request reads
        // at the same time would be a race, and the routes hold this object rather than a copy.
        reflection_->set_valid_host("rpc.internal");
        reflection_->add_service("tinyrpc.Behind.A.Gateway");
        reflection_->attach(*server_);
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<GrpcReflection> reflection_;
    std::thread loop_;
};

TEST_F(ReflectionServerTest, ListsTheServicesTheRoutesImply) {
    // The route table says `/tinyrpc.Echo/Once` and `/tinyrpc.Echo/Twice`; both are one service.
    // `/healthz` has no method after a package, so it is not a service and is not reported. The
    // reflection service lists itself, as every gRPC server does -- a client that asks is asking
    // a service that exists.
    const auto names = server_->service_names();
    ASSERT_EQ(names.size(), 3U);
    EXPECT_EQ(names[0], "grpc.reflection.v1.ServerReflection");
    EXPECT_EQ(names[1], "grpc.reflection.v1alpha.ServerReflection");
    EXPECT_EQ(names[2], "tinyrpc.Echo");

    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result =
        client.unary("/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                     view_of(list_services_request()));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::ListServices);
    // Sorted, and the explicit name sits next to the implied ones: `tinyrpc.Echo` appears once
    // although two of its methods are routed, and `/healthz` appears not at all.
    ASSERT_EQ(read.value().services.size(), 4U);
    EXPECT_EQ(read.value().services[0], "grpc.reflection.v1.ServerReflection");
    EXPECT_EQ(read.value().services[1], "grpc.reflection.v1alpha.ServerReflection");
    EXPECT_EQ(read.value().services[2], "tinyrpc.Behind.A.Gateway");
    EXPECT_EQ(read.value().services[3], "tinyrpc.Echo");
    EXPECT_EQ(read.value().valid_host, "rpc.internal");
    // The question is echoed inside the answer, so a client can attribute it.
    EXPECT_EQ(read.value().original_request, list_services_request());
}

TEST_F(ReflectionServerTest, AnswersBothVersionsTheSameWay) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto v1alpha =
        client.unary("/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                     view_of(list_services_request()));
    ASSERT_TRUE(v1alpha.has_value());
    const auto v1 = client.unary("/grpc.reflection.v1.ServerReflection/ServerReflectionInfo",
                                 view_of(list_services_request()));
    ASSERT_TRUE(v1.has_value());
    EXPECT_EQ(v1alpha.value().status, GrpcStatus::Ok);
    EXPECT_EQ(v1.value().status, GrpcStatus::Ok);
    // The two versions are the same messages, so a client gets the same bytes from either.
    EXPECT_EQ(v1alpha.value().message, v1.value().message);
}

TEST_F(ReflectionServerTest, SaysWhichQueriesItCannotAnswerYet) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    // A descriptor lookup: this commit answers the service list only, and says so in the answer
    // rather than in the status, which is where the protocol puts an error.
    const auto result =
        client.unary("/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                     view_of(symbol_request("tinyrpc.Echo")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::Error);
    EXPECT_EQ(read.value().error_code, static_cast<int>(GrpcStatus::Unimplemented));
    EXPECT_FALSE(read.value().error_message.empty());
}

TEST_F(ReflectionServerTest, RefusesARequestThatAsksNothing) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    // Only a host: no question, so the call itself fails instead of being answered with an
    // empty service list.
    const auto result =
        client.unary("/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                     view_of(std::string("\x0A\x01h", 3)));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::InvalidArgument);
}

}  // namespace
