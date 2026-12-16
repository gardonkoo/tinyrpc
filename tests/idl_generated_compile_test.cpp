#include "echo.idl.client.hpp"
#include "echo.idl.hpp"
#include "echo.idl.server.hpp"

#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using demo::echo::EchoRequest;
using demo::echo::EchoResponse;
using demo::echo::Meta;
using demo::echo::State;
using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;

class EchoServiceImpl : public demo::echo::EchoService {
public:
    Expected<EchoResponse> Echo(const EchoRequest& request) override {
        EchoResponse response;
        response.text = "pong:" + request.text;
        return response;
    }
};

std::string load_idl() {
    std::ifstream stream(TINYRPC_TEST_IDL_PATH, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

TEST(IdlcGeneratedTest, RoundTripsTypedStructs) {
    tinyrpc::idl::Schema schema;
    const auto parsed = tinyrpc::idl::parse_idl(load_idl(), schema);
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));

    EXPECT_NE(EchoRequest::descriptor(schema), nullptr);
    EXPECT_NE(EchoResponse::descriptor(schema), nullptr);
    EXPECT_NE(Meta::descriptor(schema), nullptr);

    EchoRequest request;
    request.text = "hello";
    request.count = 42;
    request.tags = {"alpha", "beta"};
    request.meta.emplace();
    request.meta->trace_id = "trace-1";
    request.meta->created_at = 1700000000;
    request.numbers = {7, -9};
    request.ratio = 0.25F;
    request.blob = std::string("\x01\x02", 2);
    request.state = State::FAILED;
    request.history.emplace_back();
    request.history.back().created_at = 5;

    Buffer encoded;
    const auto encoded_result = demo::echo::encode(request, schema, encoded);
    ASSERT_TRUE(encoded_result.has_value())
        << std::string(tinyrpc::to_string(encoded_result.error()));

    EchoRequest decoded;
    const auto decoded_result = demo::echo::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value())
        << std::string(tinyrpc::to_string(decoded_result.error()));

    EXPECT_EQ(decoded.text, "hello");
    EXPECT_EQ(decoded.count, 42);
    ASSERT_EQ(decoded.tags.size(), 2U);
    EXPECT_EQ(decoded.tags[1], "beta");
    if (const auto& meta = decoded.meta) {
        EXPECT_EQ(meta->trace_id, "trace-1");
        EXPECT_EQ(meta->created_at, 1700000000);
    } else {
        ADD_FAILURE() << "meta is missing";
    }
    ASSERT_EQ(decoded.numbers.size(), 2U);
    EXPECT_EQ(decoded.numbers[1], -9);
    EXPECT_FLOAT_EQ(decoded.ratio.value_or(-1.0F), 0.25F);
    EXPECT_EQ(decoded.blob, std::string("\x01\x02", 2));
    EXPECT_EQ(decoded.state, State::FAILED);
    ASSERT_EQ(decoded.history.size(), 1U);
    EXPECT_EQ(decoded.history[0].created_at, 5);
}

TEST(IdlcGeneratedTest, DecodesResponseWithTypedOverloads) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoResponse response;
    response.text = "pong";
    response.meta.emplace();
    response.meta->created_at = 3;

    Buffer encoded;
    ASSERT_TRUE(demo::echo::encode(response, schema, encoded).has_value());

    EchoResponse decoded;
    ASSERT_TRUE(demo::echo::decode(encoded.view(), schema, decoded).has_value());
    EXPECT_EQ(decoded.text, "pong");
    if (const auto& meta = decoded.meta) {
        EXPECT_EQ(meta->created_at, 3);
    } else {
        ADD_FAILURE() << "meta is missing";
    }
}

TEST(IdlcGeneratedTest, ReportsMissingRequiredField) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    const Buffer empty;
    EchoRequest decoded;
    const auto result = demo::echo::decode(empty.view(), schema, decoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD);
}

TEST(IdlcGeneratedTest, ReportsUnknownSchema) {
    tinyrpc::idl::Schema empty_schema;
    EchoRequest request;
    Buffer encoded;
    const auto result = demo::echo::encode(request, empty_schema, encoded);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::IDL_UNKNOWN_TYPE);
}

TEST(IdlcGeneratedTest, ClientCallsServerDispatcher) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoServiceImpl service;
    demo::echo::EchoServiceDispatcher dispatcher(service, schema);
    demo::echo::EchoServiceClient client(
        [&dispatcher](std::string_view service_name, std::string_view method,
                      tinyrpc::BufferView request) {
            EXPECT_EQ(service_name, demo::echo::EchoServiceClient::service_name());
            return dispatcher.dispatch(method, request);
        },
        schema);

    EchoRequest request;
    request.text = "ping";
    const auto response = client.Echo(request);
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().text, "pong:ping");
}

TEST(IdlcGeneratedTest, DispatcherRejectsUnknownMethod) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoServiceImpl service;
    demo::echo::EchoServiceDispatcher dispatcher(service, schema);
    const Buffer empty;
    const auto result = dispatcher.dispatch("Missing", empty.view());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::METHOD_NOT_FOUND);
}

// Full stack: typed client stub -> frame channel -> reactor -> RpcServer ->
// typed dispatcher -> user service implementation and back.
TEST(IdlcGeneratedTest, TypedCallOverFramesEndToEnd) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoServiceImpl service;
    demo::echo::EchoServiceDispatcher dispatcher(service, schema);

    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::rpc::RpcServer server(reactor);
    const auto registered = server.register_service(
        std::string(demo::echo::EchoServiceDispatcher::service_name()),
        [&dispatcher](std::string_view method, tinyrpc::BufferView request) {
            return dispatcher.dispatch(method, request);
        });
    ASSERT_TRUE(registered.has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    tinyrpc::Expected<EchoResponse> response = ErrorCode::INTERNAL_ERROR;
    {
        tinyrpc::rpc::RpcChannel channel("127.0.0.1", server.port(), 2000);
        demo::echo::EchoServiceClient client(
            [&channel](std::string_view service_name, std::string_view method,
                       tinyrpc::BufferView request) {
                return channel.call(service_name, method, request);
            },
            schema);
        EchoRequest request;
        request.text = "ping";
        response = client.Echo(request);
    }

    reactor.stop();
    loop.join();
    server.stop();

    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().text, "pong:ping");
    EXPECT_EQ(server.request_count(), 1U);
}

TEST(IdlcGeneratedTest, DispatcherEncodesIntoACallerBuffer) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoServiceImpl service;
    demo::echo::EchoServiceDispatcher dispatcher(service, schema);

    EchoRequest request;
    request.text = "ping";
    Buffer payload;
    ASSERT_TRUE(demo::echo::encode(request, schema, payload).has_value());

    Buffer out;
    ASSERT_TRUE(dispatcher.dispatch_into("Echo", payload.view(), out).has_value());
    EchoResponse response;
    ASSERT_TRUE(demo::echo::decode(out.view(), schema, response).has_value());
    EXPECT_EQ(response.text, "pong:ping");

    // An unknown method leaves the buffer as it was: a caller that reuses it can keep the
    // bytes it already wrote there.
    const std::size_t size = out.size();
    const auto missing = dispatcher.dispatch_into("Missing", payload.view(), out);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_EQ(out.size(), size);
}

// The in-place registration path end to end: generated stub registers a handler that encodes
// into the connection's scratch, and the typed client reads the answer back.
TEST(IdlcGeneratedTest, InPlaceRegistrationRoundTripsOverFrames) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    EchoServiceImpl service;
    demo::echo::EchoServiceDispatcher dispatcher(service, schema);

    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::rpc::RpcServer server(reactor);
    ASSERT_TRUE(dispatcher.register_in_place_with(server).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    tinyrpc::Expected<EchoResponse> response = ErrorCode::INTERNAL_ERROR;
    {
        tinyrpc::rpc::RpcChannel channel("127.0.0.1", server.port(), 2000);
        demo::echo::EchoServiceClient client(
            [&channel](std::string_view service_name, std::string_view method,
                       tinyrpc::BufferView request) {
                return channel.call(service_name, method, request);
            },
            schema);
        EchoRequest request;
        request.text = "ping";
        response = client.Echo(request);
    }

    reactor.stop();
    loop.join();
    server.stop();

    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().text, "pong:ping");
}

}  // namespace
