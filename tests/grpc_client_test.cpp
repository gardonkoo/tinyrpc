// The gRPC client facade, against the server in this tree: a real socket, a real service table,
// and the two things a facade exists for -- turning a path into a call, and turning a peer's
// refusal into something this framework can act on without losing what the peer said.
#include "tinyrpc/rpc/grpc_client.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_encoding.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/peer_metadata.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::HeaderField;
using tinyrpc::http2::Http2Server;
using tinyrpc::rpc::GrpcCallOptions;
using tinyrpc::rpc::GrpcClient;
using tinyrpc::rpc::GrpcFailure;
using tinyrpc::rpc::PeerMetadata;

class GrpcClientTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        server_->route("/echo/Refuses", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::PermissionDenied;
            reply.status_message = "not allowed";
            return reply;
        });
        server_->route("/echo/Precondition", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::FailedPrecondition;
            reply.status_message = "stale generation";
            return reply;
        });
        server_->route("/echo/Aborted", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.status = GrpcStatus::Aborted;
            reply.status_message = "concurrent update";
            return reply;
        });
        // Answers with every header it was given, so a leg can assert what actually reached the far
        // end rather than what the facade meant to send -- including what did not reach it.
        server_->route("/echo/Witness", [](const GrpcRequest& request) {
            std::string seen;
            for (const HeaderField& field : request.metadata) {
                if (!seen.empty()) {
                    seen.push_back('|');
                }
                seen.append(field.name).append("=").append(field.value);
            }
            GrpcReply reply;
            reply.message = seen.empty() ? "none" : seen;
            return reply;
        });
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

    void Connect(Client& client) {
        const Expected<void> connected = client.connect("127.0.0.1", port());
        ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    }

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(GrpcClientTest, AnswersWithThePeerMessage) {
    Client transport;
    Connect(transport);
    GrpcClient client(transport);

    const auto answered = client.call("echo", "Echo", BufferView(std::string_view("ping")));
    ASSERT_TRUE(answered.has_value()) << tinyrpc::rpc::to_string(answered.error());
    EXPECT_EQ(answered.value().message, "echo:ping");
    EXPECT_EQ(server_->request_count(), 1U);
}

// The refusal is an answer, not a transport failure: the peer decided it, so the status survives
// next to the code instead of being collapsed into one.
TEST_F(GrpcClientTest, MapsARefusalToTheCodeTheFrameworkActsOn) {
    Client transport;
    Connect(transport);
    GrpcClient client(transport);

    const auto answered = client.call("echo", "Refuses", BufferView(std::string_view("x")));
    ASSERT_FALSE(answered.has_value());
    const GrpcFailure& failure = answered.error();
    EXPECT_EQ(failure.code, ErrorCode::PERMISSION_DENIED);
    // Ok is the sentinel rather than Unknown: a refusal that lost its status would be a different
    // bug, and this spells that out instead of accepting either.
    EXPECT_EQ(failure.status.value_or(GrpcStatus::Ok), GrpcStatus::PermissionDenied);
    EXPECT_EQ(failure.status_message, "not allowed");
    EXPECT_NE(tinyrpc::rpc::to_string(failure).find("PERMISSION_DENIED"), std::string::npos);
}

// The three statuses with no ErrorCode of their own all land on INTERNAL_ERROR. What keeps them
// apart in a log is the status beside the code, so that is what this pins: same code, different
// lines, and each line names the status the peer actually sent.
TEST_F(GrpcClientTest, KeepsAStatusThatHasNoCodeOfItsOwn) {
    Client transport;
    Connect(transport);
    GrpcClient client(transport);

    const auto precondition =
        client.call("echo", "Precondition", BufferView(std::string_view("x")));
    ASSERT_FALSE(precondition.has_value());
    const auto aborted = client.call("echo", "Aborted", BufferView(std::string_view("x")));
    ASSERT_FALSE(aborted.has_value());

    EXPECT_EQ(precondition.error().code, ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(aborted.error().code, ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(precondition.error().status.value_or(GrpcStatus::Ok), GrpcStatus::FailedPrecondition);
    EXPECT_EQ(aborted.error().status.value_or(GrpcStatus::Ok), GrpcStatus::Aborted);

    const std::string precondition_line = tinyrpc::rpc::to_string(precondition.error());
    const std::string aborted_line = tinyrpc::rpc::to_string(aborted.error());
    EXPECT_NE(precondition_line.find("FAILED_PRECONDITION"), std::string::npos)
        << precondition_line;
    EXPECT_NE(aborted_line.find("ABORTED"), std::string::npos) << aborted_line;
    EXPECT_NE(precondition_line, aborted_line) << "two different outages, one log line";
}

// A path this facade would not split back into two names is refused before the wire, and the
// refusal carries no status: no peer said anything, so none is invented.
TEST_F(GrpcClientTest, RefusesAPathItCannotBuild) {
    Client transport;  // never connected, and it does not have to be
    GrpcClient client(transport);

    const auto answered = client.call("", "Echo", BufferView(std::string_view("x")));
    ASSERT_FALSE(answered.has_value());
    EXPECT_EQ(answered.error().code, ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(answered.error().status.has_value());
    EXPECT_EQ(tinyrpc::rpc::to_string(answered.error()), "INVALID_ARGUMENT");
}

// Metadata is the caller's own: it travels, filtered by the same rules the server applies, and
// the token is rendered in the one shape the bridge on the other side reads.
TEST_F(GrpcClientTest, CarriesTheCallersHeaders) {
    Client transport;
    Connect(transport);
    GrpcClient client(transport);

    PeerMetadata metadata;
    ASSERT_TRUE(metadata.add("x-trace", "abc123"));
    // Refused by the same filter a peer's headers meet, which is the point: a caller cannot put a
    // second deadline on the wire past the one its call was given.
    EXPECT_FALSE(metadata.add("grpc-timeout", "1H"));

    GrpcCallOptions options;
    options.metadata = &metadata;
    options.auth_token = "s3cret";
    const auto answered =
        client.call("echo", "Witness", BufferView(std::string_view("x")), options);
    ASSERT_TRUE(answered.has_value()) << tinyrpc::rpc::to_string(answered.error());
    EXPECT_NE(answered.value().message.find("x-trace=abc123"), std::string::npos)
        << answered.value().message;
    EXPECT_NE(answered.value().message.find("authorization=Bearer s3cret"), std::string::npos)
        << answered.value().message;
}

// An extra header is the caller's addition to a call, not a replacement for it: a pseudo header
// and anything the call already writes are dropped, and a second header of a name that was just
// taken is dropped too. The alternative -- last writer wins -- would let a caller replace the
// deadline it was given, which is exactly what the metadata filter on the server side refuses.
TEST_F(GrpcClientTest, ExtraHeadersCannotShadowTheCall) {
    Client transport;
    Connect(transport);

    const std::vector<HeaderField> extra{
        HeaderField{":authority", "elsewhere"},     // pseudo header: not a field
        HeaderField{"grpc-timeout", "1H"},          // the deadline was written already
        HeaderField{"content-type", "text/plain"},  // so was the content type
        HeaderField{"x-trace", "abc"},              // new, so it travels
        HeaderField{"x-trace", "def"},              // and the second one of its name does not
    };
    const auto answered =
        transport.unary("/echo/Witness", BufferView(std::string_view("x")), 0, extra);
    ASSERT_TRUE(answered.has_value()) << tinyrpc::to_string(answered.error());
    const std::string& seen = answered.value().message;
    EXPECT_NE(seen.find("x-trace=abc"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("x-trace=", seen.find("x-trace=") + 1), std::string::npos)
        << "a second header of the same name reached the peer: " << seen;
    EXPECT_EQ(seen.find("elsewhere"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("1H"), std::string::npos) << seen;
    EXPECT_EQ(seen.find("text/plain"), std::string::npos) << seen;
}

// The two directions have to agree on everything a server can produce. A status this tree answers
// with must come back as itself after a round trip through ErrorCode, or the mapping drifts one
// edit at a time and nothing notices: the facade would read a code the server never meant.
TEST(GrpcStatusMappingTest, RoundTripsEveryStatusAServerCanAnswerWith) {
    const GrpcStatus answered[] = {
        GrpcStatus::Ok,
        GrpcStatus::Cancelled,
        GrpcStatus::InvalidArgument,
        GrpcStatus::DeadlineExceeded,
        GrpcStatus::NotFound,
        GrpcStatus::AlreadyExists,
        GrpcStatus::PermissionDenied,
        GrpcStatus::ResourceExhausted,
        GrpcStatus::Unimplemented,
        GrpcStatus::Internal,
        GrpcStatus::Unavailable,
        GrpcStatus::Unauthenticated,
    };
    for (GrpcStatus status : answered) {
        const GrpcStatus back =
            tinyrpc::http2::grpc_status_from_error(tinyrpc::http2::error_from_grpc_status(status));
        EXPECT_TRUE(back == status) << tinyrpc::http2::grpc_status_name(status);
    }
}

// The ones with no code of their own, and the code they land on. Pinned here so the loss stays a
// decision someone made rather than something a later edit quietly changed.
TEST(GrpcStatusMappingTest, FoldsTheStatusesWithNoCodeOfTheirOwn) {
    const GrpcStatus folded[] = {GrpcStatus::Unknown, GrpcStatus::FailedPrecondition,
                                 GrpcStatus::Aborted, GrpcStatus::DataLoss};
    for (GrpcStatus status : folded) {
        EXPECT_EQ(tinyrpc::http2::error_from_grpc_status(status), ErrorCode::INTERNAL_ERROR)
            << tinyrpc::http2::grpc_status_name(status);
    }
}

// The facade's streamed shape against the real server: open, send, finish, read. A unary call goes
// through exactly these four, so a caller that writes its body itself is not on a second path with
// its own decoding, its own deadline or its own idea of when a stream is done.
TEST_F(GrpcClientTest, DrivesACallThroughTheStreamedVerbs) {
    Client transport;
    Connect(transport);
    GrpcClient client(transport);

    auto started = client.start("/echo/Echo");
    ASSERT_TRUE(started.has_value()) << tinyrpc::rpc::to_string(started.error());
    tinyrpc::rpc::GrpcStream stream = std::move(started.value());
    EXPECT_NE(stream.id(), 0U);
    EXPECT_TRUE(static_cast<bool>(stream));

    EXPECT_FALSE(stream.send(BufferView(std::string_view("ping"))).has_value());
    EXPECT_FALSE(stream.finish().has_value());
    const auto answered = stream.recv();
    ASSERT_TRUE(answered.has_value()) << tinyrpc::rpc::to_string(answered.error());
    EXPECT_EQ(answered.value().message, "echo:ping");
    EXPECT_EQ(server_->request_count(), 1U);

    // Read once, and the stream is spent: a second read is a local error rather than a wait.
    const auto again = stream.recv();
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error().code, ErrorCode::INVALID_ARGUMENT);
}

// The list a client advertises is the one it was handed, on the wire and in full: the peer reads
// every coding this build can decode, in the registry's order, on the head of the call.
TEST_F(GrpcClientTest, AdvertisesTheCodingsItCanDecode) {
    tinyrpc::http2::ClientOptions options;
    options.accept_encodings = tinyrpc::http2::grpc_accept_encodings();
    ASSERT_FALSE(options.accept_encodings.empty()) << "this build carries no compressor";

    Client transport(options);
    Connect(transport);
    GrpcClient client(transport);

    const auto answered = client.call("echo", "Witness", BufferView(std::string_view("x")));
    ASSERT_TRUE(answered.has_value()) << tinyrpc::rpc::to_string(answered.error());
    const std::string& seen = answered.value().message;
    EXPECT_NE(seen.find("grpc-accept-encoding="), std::string::npos) << seen;
    for (const tinyrpc::http2::AcceptedEncoding& encoding : options.accept_encodings) {
        EXPECT_NE(seen.find(encoding.name), std::string::npos)
            << encoding.name << " never reached the peer: " << seen;
    }
    EXPECT_EQ(seen.find("identity"), std::string::npos) << seen;
}

}  // namespace
