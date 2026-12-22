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

// A field of wire type 2 with its length prefix written out in full. The test messages here are
// longer than 127 bytes once a descriptor is built, so a one-byte length would silently truncate.
std::string field_string(std::uint32_t field, std::string_view value) {
    std::string out;
    tinyrpc::http2::reflection_detail::append_string_field(out, field, value);
    return out;
}

// A `FileDescriptorProto` laid out the way `protoc` lays it out: name (1), package (2),
// dependency (3), which is what the table reads, then message_type (4) and service (6) with a
// name (1) and, inside a service, method (2), which is what it indexes.
std::string descriptor_proto(
    std::string_view filename, std::string_view package,
    const std::vector<std::string>& dependencies, const std::vector<std::string>& messages,
    const std::vector<std::pair<std::string, std::vector<std::string>>>& services) {
    std::string out = field_string(1, filename);
    if (!package.empty()) {
        out += field_string(2, package);
    }
    for (const std::string& dependency : dependencies) {
        out += field_string(3, dependency);
    }
    for (const std::string& message : messages) {
        out += field_string(4, field_string(1, message));
    }
    for (const auto& service : services) {
        std::string declared = field_string(1, service.first);
        for (const std::string& method : service.second) {
            declared += field_string(2, field_string(1, method));
        }
        out += field_string(6, declared);
    }
    return out;
}

std::string echo_descriptor() {
    return descriptor_proto("echo.proto", "tinyrpc", {"common.proto"}, {"Request", "Reply"},
                            {{"Echo", {"Once", "Twice"}}});
}

std::string common_descriptor() {
    return descriptor_proto("common.proto", "tinyrpc.common", {}, {"Stamp"}, {});
}

// field 3, `file_by_filename`.
std::string filename_request(std::string_view name) {
    return field_string(3, name);
}

// field 5, `file_containing_extension{containing_type, extension_number}`.
std::string extension_request(std::string_view type) {
    std::string inner = field_string(1, type);
    tinyrpc::http2::reflection_detail::append_varint_field(inner, 2, 7);
    return field_string(5, inner);
}

// field 6, `all_extension_numbers_of_type`.
std::string extensions_of_request(std::string_view type) {
    return field_string(6, type);
}

// A `FileDescriptorProto` is an input this layer only reads names out of, so the reader is tested
// on its own: what it finds, what it does not walk, and what it refuses.
TEST(ReflectionFileTest, ReadsTheNamesAndDependenciesOutOfAFile) {
    const auto summary = tinyrpc::http2::read_file_descriptor_summary(echo_descriptor());
    ASSERT_TRUE(summary.has_value());
    EXPECT_EQ(summary.value().package, "tinyrpc");
    ASSERT_EQ(summary.value().dependencies.size(), 1U);
    EXPECT_EQ(summary.value().dependencies[0], "common.proto");
    // The file's own declarations and each method's, qualified by the package, in declaration
    // order -- a client asks for `tinyrpc.Echo.Once` when it wants to call one by name.
    const std::vector<std::string> expected = {"tinyrpc.Request", "tinyrpc.Reply", "tinyrpc.Echo",
                                               "tinyrpc.Echo.Once", "tinyrpc.Echo.Twice"};
    EXPECT_EQ(summary.value().symbols, expected);
}

TEST(ReflectionFileTest, LeavesAnUnpackagedFileUnqualified) {
    const auto summary = tinyrpc::http2::read_file_descriptor_summary(
        descriptor_proto("bare.proto", "", {}, {"A"}, {}));
    ASSERT_TRUE(summary.has_value());
    EXPECT_TRUE(summary.value().package.empty());
    ASSERT_EQ(summary.value().symbols.size(), 1U);
    EXPECT_EQ(summary.value().symbols[0], "A");
}

TEST(ReflectionFileTest, RefusesAFileItCannotRead) {
    // A declared length past the bytes: the read that overruns is the one that fails, so a
    // truncated descriptor is refused instead of indexed as far as it got.
    std::string truncated = field_string(1, "half.proto");
    truncated.append("\x12\x40", 2);  // field 2, 64 bytes to follow and none of them present
    EXPECT_FALSE(tinyrpc::http2::read_file_descriptor_summary(truncated).has_value());

    // A file declaring more names than the index will hold, in one file rather than over many.
    std::vector<std::string> too_many;
    for (std::size_t index = 0;
         index <= tinyrpc::http2::reflection_detail::GRPC_REFLECTION_MAX_SYMBOLS_PER_FILE;
         ++index) {
        too_many.push_back("M" + std::to_string(index));
    }
    EXPECT_EQ(tinyrpc::http2::read_file_descriptor_summary(
                  descriptor_proto("big.proto", "p", {}, too_many, {}))
                  .error(),
              ErrorCode::RESOURCE_EXHAUSTED);
}

TEST(ReflectionFileTest, IndexesAFileByItsNameAndItsSymbols) {
    GrpcReflection reflection;
    EXPECT_TRUE(reflection.add_file("echo.proto", echo_descriptor()));
    EXPECT_TRUE(reflection.add_file("common.proto", common_descriptor()));
    EXPECT_EQ(reflection.file_count(), 2U);

    const auto* file = reflection.file("echo.proto");
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(file->bytes, echo_descriptor());
    ASSERT_EQ(file->dependencies.size(), 1U);
    EXPECT_EQ(file->dependencies[0], "common.proto");
    EXPECT_EQ(reflection.file("nothing.proto"), nullptr);

    // A message, a service and a method each resolve to the file that declares them.
    for (const std::string symbol : {"tinyrpc.Request", "tinyrpc.Echo", "tinyrpc.Echo.Once"}) {
        const auto* owner = reflection.file_for_symbol(symbol);
        ASSERT_NE(owner, nullptr) << symbol;
        EXPECT_EQ(owner->name, "echo.proto") << symbol;
    }
    const auto* common = reflection.file_for_symbol("tinyrpc.common.Stamp");
    ASSERT_NE(common, nullptr);
    EXPECT_EQ(common->name, "common.proto");
    EXPECT_EQ(reflection.file_for_symbol("tinyrpc.Nothing"), nullptr);
}

TEST(ReflectionFileTest, RefusesAFileItCannotIndexOrHasNoRoomFor) {
    GrpcReflection reflection;
    EXPECT_FALSE(reflection.add_file("", echo_descriptor()));
    EXPECT_FALSE(reflection.add_file(
        std::string(tinyrpc::http2::GRPC_REFLECTION_MAX_FILENAME + 1, 'x'), echo_descriptor()));
    EXPECT_FALSE(reflection.add_file("echo.proto", std::string_view{}));
    // One byte past the per-file budget, refused before the bytes are read.
    EXPECT_FALSE(reflection.add_file(
        "echo.proto", std::string(tinyrpc::http2::GRPC_REFLECTION_MAX_FILE_BYTES + 1, '\0')));
    EXPECT_EQ(reflection.file_count(), 0U);
    EXPECT_EQ(reflection.symbol_count(), 0U);
}

TEST(ReflectionFileTest, ReplacingAFileForgetsTheNamesTheOldBytesDeclared) {
    GrpcReflection reflection;
    ASSERT_TRUE(reflection.add_file("echo.proto", echo_descriptor()));
    EXPECT_EQ(reflection.symbol_count(), 5U);

    // A rebuild that renamed the methods: the old symbol must not resolve to the new bytes, or a
    // client would be told to call a method that no longer exists.
    ASSERT_TRUE(reflection.add_file(
        "echo.proto",
        descriptor_proto("echo.proto", "tinyrpc", {}, {"Request"}, {{"Echo", {"Once"}}})));
    EXPECT_EQ(reflection.file_count(), 1U);
    EXPECT_EQ(reflection.symbol_count(), 3U);
    EXPECT_EQ(reflection.file_for_symbol("tinyrpc.Echo.Twice"), nullptr);
    EXPECT_EQ(reflection.file_for_symbol("tinyrpc.Reply"), nullptr);
    EXPECT_NE(reflection.file_for_symbol("tinyrpc.Echo.Once"), nullptr);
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
        // The descriptors a deployment would generate once: `echo.proto` is what the routes serve,
        // `common.proto` is the file it imports, and the table is written before the endpoint
        // starts for the same reason the service list is.
        ASSERT_TRUE(reflection_->add_file("common.proto", common_descriptor()));
        ASSERT_TRUE(reflection_->add_file("echo.proto", echo_descriptor()));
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

TEST_F(ReflectionServerTest, AnswersFileByFilenameWithItsDependenciesFirst) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const auto result =
        client.unary("/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                     view_of(filename_request("echo.proto")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::FileDescriptors);
    // The file asked for and its dependency, dependency first and the bytes exactly as they were
    // registered: a client that indexes in order then has `Stamp` before the file that uses it.
    ASSERT_EQ(read.value().file_descriptor_proto.size(), 2U);
    EXPECT_EQ(read.value().file_descriptor_proto[0], common_descriptor());
    EXPECT_EQ(read.value().file_descriptor_proto[1], echo_descriptor());
}

TEST_F(ReflectionServerTest, AnswersFileContainingSymbolWithTheSameFile) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    // A method, which is what grpcurl asks for when it is told `describe tinyrpc.Echo.Once`.
    const auto result = client.unary("/grpc.reflection.v1.ServerReflection/ServerReflectionInfo",
                                     view_of(symbol_request("tinyrpc.Echo.Once")));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::FileDescriptors);
    ASSERT_EQ(read.value().file_descriptor_proto.size(), 2U);
    EXPECT_EQ(read.value().file_descriptor_proto[1], echo_descriptor());
}

TEST_F(ReflectionServerTest, SaysNotFoundForAFileOrSymbolItDoesNotDescribe) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    for (const std::string& request :
         {filename_request("nowhere.proto"), symbol_request("tinyrpc.Nowhere")}) {
        const auto result = client.unary(
            "/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo", view_of(request));
        ASSERT_TRUE(result.has_value());
        // The call succeeds and the answer carries the error, which is where the protocol puts
        // it: a client reading `NotFound` knows its question was understood.
        EXPECT_EQ(result.value().status, GrpcStatus::Ok);
        const auto read =
            tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::Error);
        EXPECT_EQ(read.value().error_code, static_cast<int>(GrpcStatus::NotFound));
        EXPECT_FALSE(read.value().error_message.empty());
    }
}

TEST_F(ReflectionServerTest, SaysWhichQueriesItCannotAnswerYet) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    // Extensions are not modeled in this tree, so the two queries about them answer
    // `Unimplemented` -- a different sentence from `NotFound`, which would read as a symbol the
    // deployment forgot to register.
    for (const std::string& request :
         {extension_request("tinyrpc.Request"), extensions_of_request("tinyrpc.Request")}) {
        const auto result = client.unary(
            "/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo", view_of(request));
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value().status, GrpcStatus::Ok);
        const auto read =
            tinyrpc::http2::parse_reflection_response(view_of(result.value().message));
        ASSERT_TRUE(read.has_value());
        EXPECT_EQ(read.value().kind, ReflectionResponse::Kind::Error);
        EXPECT_EQ(read.value().error_code, static_cast<int>(GrpcStatus::Unimplemented));
        EXPECT_FALSE(read.value().error_message.empty());
    }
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
