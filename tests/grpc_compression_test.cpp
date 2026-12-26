// What a compressed flag and the two encoding headers mean. Every case here is decided
// without a socket and without a compressor: the rules are the contract, and the endpoint
// tests in http2_server_test.cpp drive the same rules with bytes on the wire.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/grpc_compression.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::http2::encode_grpc_message;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::parse_grpc_prefix;
using tinyrpc::http2::valid_grpc_flag;
using tinyrpc::http2::internal::choose_reply_encoding;
using tinyrpc::http2::internal::decide_request_compression;
using tinyrpc::http2::internal::is_identity_encoding;
using tinyrpc::http2::internal::list_contains_folded;

// The flag is two-valued, and the parser is where both directions judge it: 0 is a message as it
// was written, 1 is one compressed, and 2..255 is a malformed message rather than a third state.
// The old reading -- any non-zero byte means compressed -- decoded bytes under an encoding nobody
// verified and left the caller no way to tell.
TEST(GrpcCompressionRulesTest, ThePrefixFlagCarriesTwoValuesAndNoOthers) {
    const auto framed = [](std::uint8_t flag) {
        std::string bytes;
        bytes.push_back(static_cast<char>(flag));
        bytes.append("\x00\x00\x00\x03", 4);
        bytes.append("abc");
        return bytes;
    };

    const auto plain = parse_grpc_prefix(BufferView(framed(0)));
    ASSERT_TRUE(plain.has_value());
    EXPECT_FALSE(plain.value().compressed);
    EXPECT_EQ(plain.value().length, 3U);

    const auto squeezed = parse_grpc_prefix(BufferView(framed(1)));
    ASSERT_TRUE(squeezed.has_value());
    EXPECT_TRUE(squeezed.value().compressed);
    EXPECT_EQ(squeezed.value().length, 3U);

    for (const std::uint8_t flag : {2U, 3U, 0x7FU, 0xFFU}) {
        const auto refused = parse_grpc_prefix(BufferView(framed(flag)));
        ASSERT_FALSE(refused.has_value()) << "flag " << static_cast<unsigned>(flag);
        EXPECT_EQ(refused.error(), tinyrpc::ErrorCode::GRPC_INVALID_MESSAGE);
    }

    EXPECT_TRUE(valid_grpc_flag(0));
    EXPECT_TRUE(valid_grpc_flag(1));
    EXPECT_FALSE(valid_grpc_flag(2));
    EXPECT_FALSE(valid_grpc_flag(0xFF));
}

TEST(GrpcCompressionRulesTest, IdentityIsEmptyOrTheWord) {
    EXPECT_TRUE(is_identity_encoding(""));
    EXPECT_TRUE(is_identity_encoding("identity"));
    EXPECT_TRUE(is_identity_encoding("IDENTITY"));
    EXPECT_FALSE(is_identity_encoding("gzip"));
    EXPECT_FALSE(is_identity_encoding("identity "));
}

TEST(GrpcCompressionRulesTest, AcceptListIgnoresCaseSpacingAndParameters) {
    EXPECT_TRUE(list_contains_folded("gzip", "gzip"));
    EXPECT_TRUE(list_contains_folded("identity, gzip", "gzip"));
    EXPECT_TRUE(list_contains_folded("identity,gzip , deflate", "gzip"));
    EXPECT_TRUE(list_contains_folded("GZIP", "gzip"));
    EXPECT_TRUE(list_contains_folded("gzip;q=1", "gzip"));
    EXPECT_TRUE(list_contains_folded("\tgzip\t", "gzip"));
    EXPECT_TRUE(list_contains_folded("*", "*"));
    EXPECT_FALSE(list_contains_folded("identity", "gzip"));
    EXPECT_FALSE(list_contains_folded("", "gzip"));
    // A prefix is not a match: "gzip2" is a different encoding from "gzip".
    EXPECT_FALSE(list_contains_folded("gzip2", "gzip"));
}

TEST(GrpcCompressionRulesTest, UncompressedRequestIsAcceptedWhateverTheHeaderSays) {
    // `grpc-encoding` names the encoding a message *may* use; a message that skipped it is
    // still a message, so an encoding this endpoint cannot decode is not a reason to refuse.
    for (const std::string_view encoding : {"", "identity", "gzip", "br"}) {
        const auto decision = decide_request_compression(false, encoding, "gzip");
        EXPECT_FALSE(decision.decode) << encoding;
        EXPECT_EQ(decision.refusal, GrpcStatus::Ok) << encoding;
    }
}

TEST(GrpcCompressionRulesTest, CompressedRequestWithoutAUsableEncodingIsInvalid) {
    for (const std::string_view encoding : {"", "identity", "IDENTITY"}) {
        const auto decision = decide_request_compression(true, encoding, "gzip");
        EXPECT_FALSE(decision.decode) << encoding;
        EXPECT_EQ(decision.refusal, GrpcStatus::InvalidArgument) << encoding;
        EXPECT_FALSE(decision.reason.empty()) << encoding;
    }
}

TEST(GrpcCompressionRulesTest, CompressedRequestInTheEndpointsEncodingIsDecoded) {
    const auto decision = decide_request_compression(true, "gzip", "gzip");
    EXPECT_TRUE(decision.decode);
    EXPECT_EQ(decision.refusal, GrpcStatus::Ok);
    // The wire value is case insensitive, so a peer that shouts still gets its body decoded.
    EXPECT_TRUE(decide_request_compression(true, "GZIP", "gzip").decode);
}

TEST(GrpcCompressionRulesTest, CompressedRequestInAnotherEncodingIsUnimplemented) {
    const auto decision = decide_request_compression(true, "br", "gzip");
    EXPECT_FALSE(decision.decode);
    EXPECT_EQ(decision.refusal, GrpcStatus::Unimplemented);
    EXPECT_NE(decision.reason.find("br"), std::string::npos) << decision.reason;

    // An endpoint that speaks no compression at all answers the same way: the feature is
    // missing, which is what UNIMPLEMENTED says, not that the peer's bytes were malformed.
    const auto bare = decide_request_compression(true, "gzip", "");
    EXPECT_FALSE(bare.decode);
    EXPECT_EQ(bare.refusal, GrpcStatus::Unimplemented);
}

TEST(GrpcCompressionRulesTest, ReplyStaysIdentityWithoutACompressor) {
    EXPECT_EQ(choose_reply_encoding("gzip", "", 8192), "identity");
    EXPECT_EQ(choose_reply_encoding("gzip", "identity", 8192), "identity");
}

TEST(GrpcCompressionRulesTest, ReplyStaysIdentityBelowTheThreshold) {
    const std::size_t below = tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE - 1;
    EXPECT_EQ(choose_reply_encoding("gzip", "gzip", below), "identity");
    EXPECT_EQ(choose_reply_encoding("gzip", "gzip", tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE),
              "gzip");
}

TEST(GrpcCompressionRulesTest, ReplyFollowsTheCallersAcceptList) {
    const std::size_t size = tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE * 4;
    EXPECT_EQ(choose_reply_encoding("", "gzip", size), "identity");
    EXPECT_EQ(choose_reply_encoding("identity", "gzip", size), "identity");
    EXPECT_EQ(choose_reply_encoding("br", "gzip", size), "identity");
    EXPECT_EQ(choose_reply_encoding("identity, gzip", "gzip", size), "gzip");
    // `*` is how a peer says "whatever you have".
    EXPECT_EQ(choose_reply_encoding("*", "gzip", size), "gzip");
}

TEST(GrpcCompressionRulesTest, EncodeCarriesTheFlagItIsGiven) {
    const std::string payload = "hello";
    const std::string plain = encode_grpc_message(BufferView(payload), false);
    ASSERT_EQ(plain.size(), tinyrpc::http2::GRPC_PREFIX_SIZE + payload.size());
    EXPECT_EQ(plain[0], '\0');
    EXPECT_EQ(plain.substr(tinyrpc::http2::GRPC_PREFIX_SIZE), payload);

    const std::string flagged = encode_grpc_message(BufferView(payload), true);
    ASSERT_EQ(flagged.size(), tinyrpc::http2::GRPC_PREFIX_SIZE + payload.size());
    EXPECT_EQ(flagged[0], '\x01');
    EXPECT_EQ(flagged.substr(1), plain.substr(1));
    // The single argument form is still "as it is", so nothing that already framed a message
    // changes meaning because a compressed variant now exists.
    EXPECT_EQ(encode_grpc_message(BufferView(payload)), plain);
}

}  // namespace
