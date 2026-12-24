#include "tinyrpc/http/internal/content_coding.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using tinyrpc::BufferView;
using tinyrpc::http::internal::choose_content_coding;
using tinyrpc::http::internal::CodingDecision;
using tinyrpc::http::internal::CodingKind;
using tinyrpc::http::internal::format_accept_encoding;
using tinyrpc::http::internal::parse_accept_encoding;
using tinyrpc::http::internal::parse_content_encoding;

// A body the estimator calls worth compressing: structured text repeats its four byte
// sequences far above the threshold, and the size is above the constant floor the estimator
// applies on its own.
std::string compressible_body(std::size_t size) {
    std::string body;
    body.reserve(size);
    while (body.size() < size) {
        body.append("the quick brown fox jumps over the lazy dog; ");
    }
    body.resize(size);
    return body;
}

// A body the estimator calls hopeless: every four byte sequence is unique, which is what
// already entropy coded bytes look like without carrying a container magic.
std::string incompressible_body(std::size_t size) {
    std::string body;
    body.reserve(size);
    std::uint32_t counter = 0;
    while (body.size() < size) {
        for (int byte = 0; byte < 4 && body.size() < size; ++byte) {
            body.push_back(static_cast<char>((counter >> (8 * byte)) & 0xFFU));
        }
        ++counter;
    }
    return body;
}

CodingDecision decide(std::string_view accept_header,
                      const std::vector<std::string_view>& supported, std::string_view body,
                      std::size_t min_body_size = 64) {
    const auto accept = parse_accept_encoding(accept_header);
    return choose_content_coding(accept, supported, BufferView(body), min_body_size);
}

const std::vector<std::string_view>& gzip_first() {
    static const std::vector<std::string_view> codings{"gzip", "zstd", "lz4"};
    return codings;
}

TEST(ContentCodingTest, AbsentHeaderIsIdentity) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::IDENTITY);
    EXPECT_TRUE(decision.coding.empty());
}

TEST(ContentCodingTest, AdvertisedCodingIsChosen) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("gzip", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "gzip");
}

TEST(ContentCodingTest, ZeroQualityIsARefusal) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("gzip;q=0", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::IDENTITY);
}

TEST(ContentCodingTest, HigherQualityWinsOverTheSupportedOrder) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("zstd, gzip;q=0.4", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "zstd");
}

TEST(ContentCodingTest, TiesKeepTheSupportedOrder) {
    const std::string body = compressible_body(8192);
    const std::vector<std::string_view> supported{"zstd", "gzip"};
    const auto decision = decide("gzip, zstd", supported, body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "zstd");
}

TEST(ContentCodingTest, WildcardCoversACodingTheCallerDidNotName) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("*", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "gzip");
}

TEST(ContentCodingTest, WildcardRefusedLeavesNothingAcceptable) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("*;q=0", gzip_first(), body);
    // Every coding this endpoint can produce, and identity too, is refused by that header.
    EXPECT_EQ(decision.kind, CodingKind::NOT_ACCEPTABLE);
}

TEST(ContentCodingTest, RefusingIdentityWithoutAnAlternativeIsNotAcceptable) {
    const std::string body = compressible_body(8192);
    const std::vector<std::string_view> supported{"lz4"};
    const auto decision = decide("identity;q=0, gzip", supported, body);
    EXPECT_EQ(decision.kind, CodingKind::NOT_ACCEPTABLE);
}

TEST(ContentCodingTest, RefusedIdentityStillCompressesASmallBody) {
    const std::string body = compressible_body(32);
    // The caller cannot read identity, so the floor cannot win: the answer has to be a
    // coding it asked for even though the body is under the size the caller configured.
    const auto decision = decide("identity;q=0, gzip", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "gzip");
}

TEST(ContentCodingTest, SmallBodyStaysPlain) {
    const std::string body = compressible_body(32);
    const auto decision = decide("gzip", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::IDENTITY);
}

TEST(ContentCodingTest, EntropyCodedBodyStaysPlain) {
    std::string body = incompressible_body(8192);
    // A gzip member: the magic is what the estimator refuses before it counts anything.
    body[0] = static_cast<char>(0x1F);
    body[1] = static_cast<char>(0x8B);
    const auto decision = decide("gzip", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::IDENTITY);
}

TEST(ContentCodingTest, IncompressibleSampleStaysPlain) {
    const std::string body = incompressible_body(8192);
    const auto decision = decide("gzip", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::IDENTITY);
}

TEST(ContentCodingTest, MalformedQualityDoesNotDisableCompression) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("gzip;q=abc", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "gzip");
}

TEST(ContentCodingTest, NamesAreCaseInsensitive) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("GZIP", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "gzip");
}

TEST(ContentCodingTest, AnElementThatIsNotATokenIsDropped) {
    const std::string body = compressible_body(8192);
    const auto decision = decide("gz ip, zstd", gzip_first(), body);
    EXPECT_EQ(decision.kind, CodingKind::COMPRESS);
    EXPECT_EQ(decision.coding, "zstd");
}

TEST(ContentCodingTest, FormattingRoundTripsThroughTheParser) {
    const std::string header = format_accept_encoding({"gzip", "zstd"});
    EXPECT_EQ(header, "gzip, zstd");
    const auto accept = parse_accept_encoding(header);
    ASSERT_EQ(accept.codings.size(), 2U);
    EXPECT_EQ(accept.codings[0].name, "gzip");
    EXPECT_EQ(accept.codings[1].name, "zstd");
    EXPECT_DOUBLE_EQ(accept.codings[0].quality, 1.0);
}

TEST(ContentCodingTest, ContentEncodingNamesEveryLayerApplied) {
    const auto codings = parse_content_encoding("gzip, br");
    ASSERT_EQ(codings.size(), 2U);
    EXPECT_EQ(codings[0], "gzip");
    EXPECT_EQ(codings[1], "br");
}

TEST(ContentCodingTest, EmptyContentEncodingNamesNothing) {
    EXPECT_TRUE(parse_content_encoding("").empty());
    EXPECT_TRUE(parse_content_encoding("  ,  ").empty());
}

}  // namespace
