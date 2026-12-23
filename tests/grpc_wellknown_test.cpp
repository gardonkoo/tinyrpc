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
#include <vector>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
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

namespace raw_h2 = ::tinyrpc::http2::internal;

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

// One framed gRPC message, which is what a watch sends and what a status comes back in.
std::string framed(std::string_view payload) {
    return tinyrpc::http2::encode_grpc_message(BufferView(payload));
}

// Every status a watch has sent so far, in the order it sent them: one `HealthCheckResponse` per
// message, read back out of the DATA frames rather than assumed from the count.
std::vector<HealthStatus> statuses_on(const tinyrpc::test::RawH2Peer& peer,
                                      std::uint32_t stream_id) {
    std::string joined;
    for (const auto& frame : peer.frames()) {
        if (frame.type == raw_h2::FrameType::Data && frame.stream_id == stream_id) {
            joined.append(frame.payload);
        }
    }
    std::vector<HealthStatus> answers;
    std::size_t offset = 0;
    while (joined.size() - offset >= tinyrpc::http2::GRPC_PREFIX_SIZE) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(joined.data() + offset);
        const std::size_t length = (static_cast<std::size_t>(bytes[1]) << 24U) |
                                   (static_cast<std::size_t>(bytes[2]) << 16U) |
                                   (static_cast<std::size_t>(bytes[3]) << 8U) |
                                   static_cast<std::size_t>(bytes[4]);
        if (joined.size() - offset - tinyrpc::http2::GRPC_PREFIX_SIZE < length) {
            break;
        }
        const auto read = tinyrpc::http2::parse_health_check_response(BufferView(
            std::string_view(joined).substr(offset + tinyrpc::http2::GRPC_PREFIX_SIZE, length)));
        if (read.has_value()) {
            answers.push_back(read.value());
        }
        offset += tinyrpc::http2::GRPC_PREFIX_SIZE + length;
    }
    return answers;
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
        Http2Server::Options options;
        // `Watch` is server streaming, so the endpoint needs a pool to run a handler that blocks
        // between answers; `Check` would work either way.
        pool_ = std::make_shared<tinyrpc::ThreadPool>();
        ASSERT_TRUE(pool_->start().has_value());
        options.handler_pool = pool_;
        server_ = std::make_unique<Http2Server>(reactor_, options);
        health_ = std::make_unique<GrpcHealth>();
        health_->set_status("db", HealthStatus::NotServing);
        health_->attach(*server_);
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
        pool_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    std::unique_ptr<tinyrpc::test::RawH2Peer> connect_peer() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", server_->port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return nullptr;
        }
        auto peer = std::make_unique<tinyrpc::test::RawH2Peer>(socket->get());
        EXPECT_TRUE(peer->handshake());
        socket_.push_back(std::move(socket.value()));
        return peer;
    }

    DefaultReactor reactor_;
    std::shared_ptr<tinyrpc::ThreadPool> pool_;
    std::unique_ptr<Http2Server> server_;
    std::unique_ptr<GrpcHealth> health_;
    std::vector<tinyrpc::FdGuard> socket_;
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

TEST_F(HealthServerTest, StreamsTheStatusAWatchAsksFor) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/grpc.health.v1.Health/Watch"));
    ASSERT_TRUE(peer->data(1, framed(health_request("db")), false));
    ASSERT_TRUE(peer->pump_until([&] { return statuses_on(*peer, 1).size() == 1U; }));
    EXPECT_EQ(statuses_on(*peer, 1).front(), HealthStatus::NotServing);

    // The change reaches the watcher on the stream it already has, which is the point of a health
    // watch: the load balancer learns about it without polling or reconnecting.
    ASSERT_TRUE(health_->set_status("db", HealthStatus::Serving));
    ASSERT_TRUE(peer->pump_until([&] { return statuses_on(*peer, 1).size() == 2U; }));
    ASSERT_EQ(statuses_on(*peer, 1).size(), 2U);
    EXPECT_EQ(statuses_on(*peer, 1).back(), HealthStatus::Serving);

    // A status the table already holds is not a change: re-asserting it sends nothing.
    ASSERT_TRUE(health_->set_status("db", HealthStatus::Serving));
    EXPECT_FALSE(peer->stream_closed(1));

    // And the watch ends when the caller goes, not before: the handler is let go within one poll
    // interval, which is what keeps a streamed probe from holding a worker for ever.
    ASSERT_TRUE(peer->reset(1, raw_h2::FrameError::Cancel));
}

TEST_F(HealthServerTest, SaysNotFoundToAWatchOnAServiceNobodyRegistered) {
    auto peer = connect_peer();
    ASSERT_TRUE(peer != nullptr);
    ASSERT_TRUE(peer->open_call("/grpc.health.v1.Health/Watch"));
    ASSERT_TRUE(peer->data(1, framed(health_request("cache")), false));
    // The same answer `Check` gives it: a watch on a service that does not exist could never
    // change, so the stream is ended with the reason instead of held open for ever.
    ASSERT_TRUE(peer->pump_until([&] { return peer->stream_closed(1); }));
    EXPECT_EQ(peer->grpc_status(1), static_cast<int>(GrpcStatus::NotFound));
    EXPECT_TRUE(statuses_on(*peer, 1).empty());
}

}  // namespace
