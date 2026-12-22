// The gRPC layer on its own: the five byte message prefix, the status vocabulary, and the
// trailers a Trailers-Only reply carries. Nothing here touches a socket, because these are
// the pure functions the endpoint calls and a wrong status name or a misread length shows
// up at a foreign client long before it shows up in a local test.
#include "tinyrpc/http2/grpc.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::http2::encode_grpc_message;
using tinyrpc::http2::GRPC_CONTENT_TYPE;
using tinyrpc::http2::GRPC_MESSAGE_LIMIT;
using tinyrpc::http2::GRPC_PREFIX_SIZE;
using tinyrpc::http2::grpc_status_from_error;
using tinyrpc::http2::grpc_status_name;
using tinyrpc::http2::grpc_trailers;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::parse_grpc_prefix;

TEST(Http2GrpcTest, NamesEveryStatusTheWayTheSpecDoes) {
    // The numbers are the API: a client reads grpc-status by number, so the table is spelled
    // out here rather than derived from the enum.
    const std::vector<std::pair<std::uint32_t, std::string_view>> expected{
        {0, "OK"},
        {1, "CANCELLED"},
        {2, "UNKNOWN"},
        {3, "INVALID_ARGUMENT"},
        {4, "DEADLINE_EXCEEDED"},
        {5, "NOT_FOUND"},
        {6, "ALREADY_EXISTS"},
        {7, "PERMISSION_DENIED"},
        {8, "RESOURCE_EXHAUSTED"},
        {9, "FAILED_PRECONDITION"},
        {10, "ABORTED"},
        {11, "OUT_OF_RANGE"},
        {12, "UNIMPLEMENTED"},
        {13, "INTERNAL"},
        {14, "UNAVAILABLE"},
        {15, "DATA_LOSS"},
        {16, "UNAUTHENTICATED"},
    };
    for (const auto& [number, name] : expected) {
        const auto status = static_cast<GrpcStatus>(number);
        EXPECT_EQ(grpc_status_name(status), name) << "status " << number;
    }
    // A number the protocol does not define still has to say something in a log line.
    EXPECT_EQ(grpc_status_name(static_cast<GrpcStatus>(99)), "UNKNOWN");
}

TEST(Http2GrpcTest, MapsOurErrorsOntoTheirStatuses) {
    EXPECT_EQ(grpc_status_from_error(ErrorCode::OK), GrpcStatus::Ok);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::INVALID_ARGUMENT), GrpcStatus::InvalidArgument);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::TRUNCATED), GrpcStatus::InvalidArgument)
        << "a body that stops inside its own prefix is the caller's fault";
    EXPECT_EQ(grpc_status_from_error(ErrorCode::NOT_FOUND), GrpcStatus::NotFound);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::ALREADY_EXISTS), GrpcStatus::AlreadyExists);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::UNAUTHENTICATED), GrpcStatus::Unauthenticated);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::PERMISSION_DENIED), GrpcStatus::PermissionDenied);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::LIMIT_EXCEEDED), GrpcStatus::ResourceExhausted);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::CONNECTION_TIMEOUT), GrpcStatus::DeadlineExceeded);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::RPC_CANCELLED), GrpcStatus::Cancelled);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::CIRCUIT_OPEN), GrpcStatus::Unavailable);
    EXPECT_EQ(grpc_status_from_error(ErrorCode::NOT_SUPPORTED), GrpcStatus::Unimplemented);
    // Everything the two vocabularies do not share lands on INTERNAL, which is a claim
    // about us rather than about the request.
    EXPECT_EQ(grpc_status_from_error(ErrorCode::INTERNAL_ERROR), GrpcStatus::Internal);
}

TEST(Http2GrpcTest, PrefixRoundTripsAMessage) {
    const std::string body("a message");
    const std::string framed = encode_grpc_message(BufferView(body));
    ASSERT_EQ(framed.size(), GRPC_PREFIX_SIZE + body.size());
    EXPECT_EQ(framed[0], '\0') << "the compressed flag is always clear on the way out";

    const auto prefix = parse_grpc_prefix(BufferView(framed));
    ASSERT_TRUE(prefix.has_value());
    EXPECT_FALSE(prefix.value().compressed);
    EXPECT_EQ(prefix.value().length, body.size());
    EXPECT_EQ(framed.substr(GRPC_PREFIX_SIZE), body);
}

TEST(Http2GrpcTest, PrefixCarriesAnEmptyMessage) {
    const std::string framed = encode_grpc_message(BufferView());
    ASSERT_EQ(framed.size(), GRPC_PREFIX_SIZE);
    const auto prefix = parse_grpc_prefix(BufferView(framed));
    ASSERT_TRUE(prefix.has_value());
    EXPECT_EQ(prefix.value().length, 0U);
}

TEST(Http2GrpcTest, RefusesAPrefixItCannotTrust) {
    const std::string short_prefix(4, '\0');
    const auto truncated = parse_grpc_prefix(BufferView(short_prefix));
    ASSERT_FALSE(truncated.has_value());
    EXPECT_EQ(truncated.error(), ErrorCode::TRUNCATED);

    // One byte in front of the length: the flag is reported rather than judged. Whether a
    // compressed body may arrive is a question about `grpc-encoding` and about what this build
    // decodes, and the parser holds neither, so it says what the wire says.
    std::string compressed("\x01\x00\x00\x00\x04", GRPC_PREFIX_SIZE);
    const auto flagged = parse_grpc_prefix(BufferView(compressed));
    ASSERT_TRUE(flagged.has_value());
    EXPECT_TRUE(flagged.value().compressed);
    EXPECT_EQ(flagged.value().length, 4U);

    // The length limit applies to a compressed message too, which is the bound on what a peer
    // may send; what it expands into is bounded where it is decoded.
    const std::uint32_t oversize = static_cast<std::uint32_t>(GRPC_MESSAGE_LIMIT) + 1U;
    std::string too_big("\x01", 1);
    too_big.push_back(static_cast<char>((oversize >> 24U) & 0xFFU));
    too_big.push_back(static_cast<char>((oversize >> 16U) & 0xFFU));
    too_big.push_back(static_cast<char>((oversize >> 8U) & 0xFFU));
    too_big.push_back(static_cast<char>(oversize & 0xFFU));
    const auto limited = parse_grpc_prefix(BufferView(too_big));
    ASSERT_FALSE(limited.has_value());
    EXPECT_EQ(limited.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST(Http2GrpcTest, TrailersCarryTheStatusAndNothingElseWhenThereIsNoMessage) {
    const auto trailers = grpc_trailers(GrpcStatus::Ok, "");
    ASSERT_EQ(trailers.size(), 1U);
    EXPECT_EQ(trailers[0].first, "grpc-status");
    EXPECT_EQ(trailers[0].second, "0");

    const auto failed = grpc_trailers(GrpcStatus::Unimplemented, "no such method");
    ASSERT_EQ(failed.size(), 2U);
    EXPECT_EQ(failed[0].second, "12");
    EXPECT_EQ(failed[1].first, "grpc-message");
    EXPECT_EQ(failed[1].second, "no such method");
}

// The gRPC wire format percent-encodes the message, so a client that decodes the field
// reads the text it was given: a newline is `%0A`, the percent sign itself is `%25`, and a
// byte above ASCII goes out as two hex digits.
TEST(Http2GrpcTest, TrailersPercentEncodeWhatAHeaderFieldCannotCarry) {
    const auto encoded = grpc_trailers(GrpcStatus::Internal, "two\nlines");
    ASSERT_EQ(encoded.size(), 2U);
    EXPECT_EQ(encoded[1].second, "two%0Alines");

    const auto percent = grpc_trailers(GrpcStatus::Internal, "100% done");
    EXPECT_EQ(percent[1].second, "100%25 done");

    const auto wide = grpc_trailers(GrpcStatus::Internal, std::string("\xC3\xA9"));
    EXPECT_EQ(wide[1].second, "%C3%A9");

    // The cap counts the bytes on the wire and never cuts an escape in half.
    const auto long_message = grpc_trailers(GrpcStatus::Internal, std::string(200, 'x'));
    ASSERT_EQ(long_message.size(), 2U);
    EXPECT_EQ(long_message[1].second, std::string(128, 'x'));

    const auto escapes = grpc_trailers(GrpcStatus::Internal, std::string(100, '\n'));
    std::string expected;
    for (std::size_t index = 0; index < 42U; ++index) {
        expected += "%0A";
    }
    EXPECT_EQ(escapes[1].second, expected);
}

TEST(Http2GrpcTest, ConstantsMatchTheWireFormat) {
    EXPECT_EQ(GRPC_CONTENT_TYPE, "application/grpc");
    EXPECT_EQ(GRPC_PREFIX_SIZE, 5U);
    EXPECT_EQ(GRPC_MESSAGE_LIMIT, static_cast<std::size_t>(tinyrpc::GRPC_MAX_MESSAGE_SIZE));
}

}  // namespace