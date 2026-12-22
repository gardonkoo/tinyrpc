// `grpc.health.v1.Health` and the two services this endpoint can only refuse.
//
// The first half drives the messages without a socket: `HealthCheckRequest` is one optional name
// and `HealthCheckResponse` is one enum, so what can go wrong is a wire form read loosely or a
// table answering for a service nobody registered. The second half runs the routes over a real
// socket and a real client, because "the health probe a load balancer sends reads SERVING" is
// the only claim that matters and it is a claim about bytes.
#include "tinyrpc/http2/grpc_wellknown.hpp"
#include "test_socket_compat.hpp"  // IWYU pragma: keep

#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcHealth;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::HealthStatus;
using tinyrpc::http2::Http2Server;

BufferView view_of(const std::string& text) {
    return BufferView(std::string_view(text));
}

// The wire form a client writes for `HealthCheckRequest{service: name}`: field 1, length
// delimited, where a name of 127 bytes or fewer fits in one length byte and longer ones do not.
std::string health_request(std::string_view service) {
    std::string out;
    out.push_back('\x0A');
    out.push_back(static_cast<char>(service.size()));
    out.append(service);
    return out;
}

TEST(HealthMessageTest, ReadsTheServiceNameARequestCarries) {
    const auto name = tinyrpc::http2::parse_health_check_request(view_of(health_request("db")));
    ASSERT_TRUE(name.has_value());
    EXPECT_EQ(name.value(), "db");
}

TEST(HealthMessageTest, ReadsAnEmptyRequestAsTheWholeServer) {
    const auto name = tinyrpc::http2::parse_health_check_request(view_of(std::string()));
    ASSERT_TRUE(name.has_value());
    EXPECT_TRUE(name.value().empty());
}

TEST(HealthMessageTest, RefusesARequestItDoesNotUnderstand) {
    // A field this message does not have, a truncated length, and a length past the bytes that
    // follow it. Each is a different reason to say so rather than answer SERVING.
    EXPECT_FALSE(tinyrpc::http2::parse_health_check_request(view_of(std::string("\x10\x01", 2)))
                     .has_value());
    EXPECT_EQ(tinyrpc::http2::parse_health_check_request(view_of(std::string("\x0A", 1))).error(),
              tinyrpc::ErrorCode::TRUNCATED);
    EXPECT_EQ(tinyrpc::http2::parse_health_check_request(view_of(std::string("\x0A\x05", 2) + "db"))
                  .error(),
              tinyrpc::ErrorCode::TRUNCATED);
    // A varint field where a length delimited one belongs.
    EXPECT_FALSE(tinyrpc::http2::parse_health_check_request(view_of(std::string("\x08\x01", 2)))
                     .has_value());
}

TEST(HealthMessageTest, RefusesAServiceNamePastTheBudget) {
    const std::string too_long(tinyrpc::http2::GRPC_HEALTH_MAX_SERVICE_NAME + 1, 's');
    std::string wire;
    wire.push_back('\x0A');
    tinyrpc::http2::append_protobuf_varint(wire, too_long.size());
    wire.append(too_long);
    EXPECT_EQ(tinyrpc::http2::parse_health_check_request(view_of(wire)).error(),
              tinyrpc::ErrorCode::LIMIT_EXCEEDED);
}

TEST(HealthMessageTest, WritesTheStatusAsTheOneFieldAResponseHas) {
    EXPECT_EQ(tinyrpc::http2::encode_health_check_response(HealthStatus::Serving),
              std::string("\x08\x01", 2));
    EXPECT_EQ(tinyrpc::http2::encode_health_check_response(HealthStatus::NotServing),
              std::string("\x08\x02", 2));
    EXPECT_EQ(tinyrpc::http2::encode_health_check_response(HealthStatus::ServiceUnknown),
              std::string("\x08\x03", 2));
    // A default value writes nothing, which is what every protobuf encoder does.
    EXPECT_TRUE(tinyrpc::http2::encode_health_check_response(HealthStatus::Unknown).empty());
}

TEST(HealthMessageTest, ReadsBackWhatItWrote) {
    for (const HealthStatus status : {HealthStatus::Unknown, HealthStatus::Serving,
                                      HealthStatus::NotServing, HealthStatus::ServiceUnknown}) {
        const std::string wire = tinyrpc::http2::encode_health_check_response(status);
        const auto read = tinyrpc::http2::parse_health_check_response(view_of(wire));
        ASSERT_TRUE(read.has_value()) << tinyrpc::http2::health_status_name(status);
        EXPECT_EQ(read.value(), status);
    }
    // A status the protocol does not define is not read as the nearest one it does.
    EXPECT_FALSE(tinyrpc::http2::parse_health_check_response(view_of(std::string("\x08\x09", 2)))
                     .has_value());
}

TEST(HealthMessageTest, AnswersForTheWholeServerUnlessTold) {
    GrpcHealth health;
    EXPECT_EQ(health.status(""), HealthStatus::Serving);
    // A named service nobody registered is not healthy by default: the protocol asks for
    // NOT_FOUND, and a load balancer reads that as "do not send me here".
    EXPECT_EQ(health.status("db"), HealthStatus::ServiceUnknown);
    EXPECT_TRUE(health.set_status("db", HealthStatus::NotServing));
    EXPECT_EQ(health.status("db"), HealthStatus::NotServing);
    EXPECT_TRUE(health.set_status("", HealthStatus::NotServing));
    EXPECT_EQ(health.status(""), HealthStatus::NotServing);
    EXPECT_TRUE(health.erase(""));
    EXPECT_EQ(health.status(""), HealthStatus::Serving) << "back to what an unset table answers";
}

TEST(HealthMessageTest, RefusesToGrowPastItsTableOrItsNameBudget) {
    GrpcHealth health;
    for (std::size_t i = 0; i < tinyrpc::http2::GRPC_HEALTH_MAX_SERVICES; ++i) {
        EXPECT_TRUE(health.set_status("svc" + std::to_string(i), HealthStatus::Serving));
    }
    EXPECT_EQ(health.size(), tinyrpc::http2::GRPC_HEALTH_MAX_SERVICES);
    // Full means full: a new name is refused rather than evicting one the deployment reports on.
    EXPECT_FALSE(health.set_status("one-too-many", HealthStatus::Serving));
    // An existing name still moves, since that is a status change and not a new entry.
    EXPECT_TRUE(health.set_status("svc0", HealthStatus::NotServing));
    const std::string too_long(tinyrpc::http2::GRPC_HEALTH_MAX_SERVICE_NAME + 1, 'x');
    EXPECT_FALSE(health.set_status(too_long, HealthStatus::Serving));
    EXPECT_EQ(health.size(), tinyrpc::http2::GRPC_HEALTH_MAX_SERVICES);
}

TEST(HealthMessageTest, AnswersARequestWithoutASocket) {
    GrpcHealth health;
    health.set_status("db", HealthStatus::NotServing);

    GrpcRequest request;
    request.message = health_request("db");
    const auto refused = health.check(request);
    EXPECT_EQ(refused.status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_health_check_response(view_of(refused.message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value(), HealthStatus::NotServing);

    request.message = health_request("");
    const auto overall = health.check(request);
    EXPECT_EQ(overall.status, GrpcStatus::Ok);
    EXPECT_EQ(overall.message, std::string("\x08\x01", 2));

    request.message = health_request("cache");
    const auto missing = health.check(request);
    EXPECT_EQ(missing.status, GrpcStatus::NotFound);
    EXPECT_EQ(missing.status_message, "unknown service cache");
    EXPECT_TRUE(missing.message.empty());

    request.message = std::string("\x10\x01", 2);
    const auto malformed = health.check(request);
    EXPECT_EQ(malformed.status, GrpcStatus::InvalidArgument);
}

class HealthServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
        health_ = std::make_unique<GrpcHealth>();
        health_->set_status("db", HealthStatus::NotServing);
        health_->attach(*server_);
        tinyrpc::http2::refuse_reflection(*server_);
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
    std::unique_ptr<GrpcHealth> health_;
    std::thread loop_;
};

TEST_F(HealthServerTest, AnswersTheProbeALoadBalancerSends) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());
    const std::string request = health_request("");
    const auto result = client.unary("/grpc.health.v1.Health/Check", view_of(request));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_health_check_response(view_of(result.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value(), HealthStatus::Serving);
}

TEST_F(HealthServerTest, AnswersPerServiceAndSaysSoForAnUnknownOne) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());

    const std::string named = health_request("db");
    const auto known = client.unary("/grpc.health.v1.Health/Check", view_of(named));
    ASSERT_TRUE(known.has_value());
    EXPECT_EQ(known.value().status, GrpcStatus::Ok);
    const auto read = tinyrpc::http2::parse_health_check_response(view_of(known.value().message));
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value(), HealthStatus::NotServing);

    const std::string unknown = health_request("cache");
    const auto missing = client.unary("/grpc.health.v1.Health/Check", view_of(unknown));
    ASSERT_TRUE(missing.has_value());
    EXPECT_EQ(missing.value().status, GrpcStatus::NotFound);
    EXPECT_EQ(missing.value().status_message, "unknown service cache");
}

TEST_F(HealthServerTest, SaysTheServerIsNotServingOnceItStartsDraining) {
    ASSERT_TRUE(health_->set_status("db", HealthStatus::Serving));
    ASSERT_EQ(health_->status(""), HealthStatus::Serving);
    server_->drain(std::chrono::milliseconds(5));
    // The observer runs on the reactor thread, which is the thread drain() posted it to; the
    // status is read here, so wait for the post rather than assuming drain() outran it.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (health_->status("") != HealthStatus::NotServing &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(health_->status(""), HealthStatus::NotServing);
    // The per-service entries the deployment set are untouched: a drain is about the endpoint,
    // not about the services it can no longer reach.
    EXPECT_EQ(health_->status("db"), HealthStatus::Serving) << "still what it was set to";
}

TEST_F(HealthServerTest, SaysWatchAndReflectionAreNotServedYet) {
    Client client;
    ASSERT_TRUE(client.connect("127.0.0.1", port()).has_value());

    const std::string request = health_request("");
    const auto watch = client.unary("/grpc.health.v1.Health/Watch", view_of(request));
    ASSERT_TRUE(watch.has_value());
    EXPECT_EQ(watch.value().status, GrpcStatus::Unimplemented);
    EXPECT_NE(watch.value().status_message.find("#121"), std::string::npos);

    for (const char* path : {"/grpc.reflection.v1alpha.ServerReflection/ServerReflectionInfo",
                             "/grpc.reflection.v1.ServerReflection/ServerReflectionInfo"}) {
        const auto refused = client.unary(path, view_of(request));
        ASSERT_TRUE(refused.has_value()) << path;
        EXPECT_EQ(refused.value().status, GrpcStatus::Unimplemented) << path;
        // The reason, not "no handler for": a caller reading this learns it may retry with a
        // descriptor set instead of concluding the server has no reflection at all.
        EXPECT_NE(refused.value().status_message.find("#120"), std::string::npos) << path;
    }
}

}  // namespace
