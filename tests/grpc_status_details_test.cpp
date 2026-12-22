// `grpc-status-details-bin`: the protobuf message it carries, the base64 that lets it travel in
// a header, and the budget an endpoint holds a handler's Status to. Written against the bytes
// rather than against a protobuf runtime, because there is no protobuf runtime in this tree --
// the point of the hand written codec is that `google.rpc.Status` is three fields.
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/util/base64.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::base64_decode;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::http2::encode_grpc_status_details;
using tinyrpc::http2::grpc_status_details_fit;
using tinyrpc::http2::GRPC_STATUS_DETAILS_MAX_BYTES;
using tinyrpc::http2::GRPC_STATUS_DETAILS_MAX_ENTRIES;
using tinyrpc::http2::grpc_trailers;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::GrpcStatusDetail;
using tinyrpc::http2::GrpcStatusDetails;
using tinyrpc::http2::parse_grpc_status_details;

GrpcStatusDetails sample_status() {
    GrpcStatusDetails status;
    status.code = GrpcStatus::PermissionDenied;
    status.message = "denied";
    status.details.push_back(GrpcStatusDetail{"type.googleapis.com/x", std::string("\x01\x02", 2)});
    return status;
}

const std::string* trailer_value(const std::vector<std::pair<std::string, std::string>>& trailers,
                                 std::string_view name) {
    for (const auto& trailer : trailers) {
        if (trailer.first == name) {
            return &trailer.second;
        }
    }
    return nullptr;
}

TEST(GrpcStatusDetailsTest, EncodesTheThreeFieldsProtobufWould) {
    const std::string encoded = encode_grpc_status_details(sample_status());
    // field 1, varint: code 7
    ASSERT_GT(encoded.size(), 6U);
    EXPECT_EQ(encoded[0], '\x08');
    EXPECT_EQ(encoded[1], '\x07');
    // field 2, length delimited: "denied"
    EXPECT_EQ(encoded[2], '\x12');
    EXPECT_EQ(encoded[3], static_cast<char>(6));
    EXPECT_EQ(encoded.substr(4, 6), "denied");
    // field 3, length delimited: an Any whose own fields are the type url and the value
    EXPECT_EQ(encoded[10], '\x1A');
    const std::string any = encoded.substr(11);
    ASSERT_EQ(any.size(), 28U) << "the Any's length byte plus the 27 bytes it counts";
    EXPECT_EQ(any[0], static_cast<char>(27)) << "the length of the Any, which is 27 bytes";
    EXPECT_EQ(any[1], '\x0A');  // field 1 of Any
    EXPECT_EQ(any[2], static_cast<char>(21));
    EXPECT_EQ(any.substr(3, 21), "type.googleapis.com/x");
    EXPECT_EQ(any[24], '\x12');  // field 2 of Any
    EXPECT_EQ(any[25], static_cast<char>(2));
    EXPECT_EQ(any.substr(26), std::string("\x01\x02", 2));
}

TEST(GrpcStatusDetailsTest, RoundTripsCodeMessageAndDetails) {
    const GrpcStatusDetails status = sample_status();
    const auto parsed = parse_grpc_status_details(BufferView(encode_grpc_status_details(status)));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().code, GrpcStatus::PermissionDenied);
    EXPECT_EQ(parsed.value().message, "denied");
    ASSERT_EQ(parsed.value().details.size(), 1U);
    EXPECT_EQ(parsed.value().details[0].type_url, "type.googleapis.com/x");
    EXPECT_EQ(parsed.value().details[0].value, std::string("\x01\x02", 2));

    // Defaults are omitted, so an OK status with nothing to say encodes to nothing and parses
    // back to the same defaults.
    const std::string empty = encode_grpc_status_details(GrpcStatusDetails{});
    EXPECT_TRUE(empty.empty());
    const auto parsed_empty = parse_grpc_status_details(BufferView(empty));
    ASSERT_TRUE(parsed_empty.has_value());
    EXPECT_EQ(parsed_empty.value().code, GrpcStatus::Ok);
    EXPECT_TRUE(parsed_empty.value().message.empty());
    EXPECT_TRUE(parsed_empty.value().details.empty());
}

TEST(GrpcStatusDetailsTest, SkipsFieldsItDoesNotKnow) {
    // field 5 varint, field 4 length delimited, then a real code: a newer peer's extra fields
    // must not turn a readable status into a failed call.
    std::string bytes;
    bytes.append("\x28\x2A", 2);
    bytes.append(
        "\x22\x03"
        "abc",
        5);
    bytes.append("\x08\x05", 2);
    const auto parsed = parse_grpc_status_details(BufferView(bytes));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().code, GrpcStatus::NotFound);
}

TEST(GrpcStatusDetailsTest, RefusesWhatItCannotRead) {
    // A length that runs past the end.
    EXPECT_EQ(parse_grpc_status_details(BufferView(std::string("\x12\x05"
                                                               "ab",
                                                               3)))
                  .error(),
              ErrorCode::TRUNCATED);
    // A varint that never terminates.
    EXPECT_EQ(parse_grpc_status_details(BufferView(std::string("\x08\xFF", 2))).error(),
              ErrorCode::TRUNCATED);
    // A code that is not one of the seventeen gRPC statuses.
    EXPECT_EQ(parse_grpc_status_details(BufferView(std::string("\x08\x63", 2))).error(),
              ErrorCode::INVALID_ARGUMENT);
    // A wire type Status has no field for, groups included.
    EXPECT_EQ(parse_grpc_status_details(BufferView(std::string("\x0B", 1))).error(),
              ErrorCode::INVALID_ARGUMENT);
}

TEST(GrpcStatusDetailsTest, ObeysTheByteAndEntryBudgets) {
    EXPECT_EQ(
        parse_grpc_status_details(BufferView(std::string(GRPC_STATUS_DETAILS_MAX_BYTES + 1, '\0')))
            .error(),
        ErrorCode::LIMIT_EXCEEDED);

    GrpcStatusDetails too_many;
    too_many.code = GrpcStatus::Internal;
    for (std::size_t index = 0; index <= GRPC_STATUS_DETAILS_MAX_ENTRIES; ++index) {
        too_many.details.push_back(GrpcStatusDetail{"type.googleapis.com/x", "v"});
    }
    EXPECT_EQ(parse_grpc_status_details(BufferView(encode_grpc_status_details(too_many))).error(),
              ErrorCode::LIMIT_EXCEEDED);
}

TEST(GrpcStatusDetailsTest, TrailersCarryTheRichStatusOnlyWhenThereIsSomethingToSay) {
    const auto plain = grpc_trailers(GrpcStatus::PermissionDenied, "denied");
    ASSERT_EQ(plain.size(), 2U);
    EXPECT_EQ(plain[0].first, "grpc-status");
    EXPECT_EQ(plain[1].first, "grpc-message");
    EXPECT_EQ(trailer_value(plain, "grpc-status-details-bin"), nullptr);

    const auto rich =
        grpc_trailers(GrpcStatus::PermissionDenied, "denied", sample_status().details);
    ASSERT_EQ(rich.size(), 3U);
    const std::string* trailer = trailer_value(rich, "grpc-status-details-bin");
    ASSERT_NE(trailer, nullptr);
    const auto decoded = base64_decode(*trailer, GRPC_STATUS_DETAILS_MAX_BYTES);
    ASSERT_TRUE(decoded.has_value());
    const auto parsed = parse_grpc_status_details(decoded.value().view());
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed.value().code, GrpcStatus::PermissionDenied);
    // The Status repeats the message the header carries, so a peer that reads either is told
    // the same thing.
    EXPECT_EQ(parsed.value().message, "denied");
    ASSERT_EQ(parsed.value().details.size(), 1U);
    EXPECT_EQ(parsed.value().details[0].type_url, "type.googleapis.com/x");
}

TEST(GrpcStatusDetailsTest, DropsAStatusThatDoesNotFitRatherThanTruncatingIt) {
    std::vector<GrpcStatusDetail> oversized;
    oversized.push_back(GrpcStatusDetail{"type.googleapis.com/big",
                                         std::string(GRPC_STATUS_DETAILS_MAX_BYTES, 'x')});
    EXPECT_FALSE(grpc_status_details_fit(GrpcStatus::Internal, "boom", oversized));
    const auto trailers = grpc_trailers(GrpcStatus::Internal, "boom", oversized);
    EXPECT_EQ(trailer_value(trailers, "grpc-status-details-bin"), nullptr)
        << "a truncating Status would decode to a different message, so it goes whole";
    const std::string* code = trailer_value(trailers, "grpc-status");
    ASSERT_NE(code, nullptr);
    EXPECT_EQ(*code, std::string("13")) << "the code and the message still arrive";
}

}  // namespace
