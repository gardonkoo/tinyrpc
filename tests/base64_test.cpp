// Base64 is what a `-bin` gRPC header is written in, so the cases that matter are the ones a
// peer can get wrong: the RFC vectors, missing padding, junk, and a value that would decode to
// more than the reader agreed to hold.
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/util/base64.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::base64_decode;
using tinyrpc::base64_encode;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;

std::string encode(std::string_view text) {
    return base64_encode(BufferView(text));
}

TEST(Base64Test, EncodesTheRfc4648Vectors) {
    EXPECT_EQ(encode(""), "");
    EXPECT_EQ(encode("f"), "Zg==");
    EXPECT_EQ(encode("fo"), "Zm8=");
    EXPECT_EQ(encode("foo"), "Zm9v");
    EXPECT_EQ(encode("foob"), "Zm9vYg==");
    EXPECT_EQ(encode("fooba"), "Zm9vYmE=");
    EXPECT_EQ(encode("foobar"), "Zm9vYmFy");
}

TEST(Base64Test, RoundTripsEveryByte) {
    std::string bytes;
    for (int value = 0; value < 256; ++value) {
        bytes.push_back(static_cast<char>(value));
    }
    const std::string encoded = base64_encode(BufferView(bytes));
    ASSERT_EQ(encoded.size() % 4, 0U);
    const auto decoded = base64_decode(encoded, bytes.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().view().as_string_view(), bytes);
}

TEST(Base64Test, AcceptsAValueWithoutPadding) {
    // Unpadded is unambiguous -- the symbol count already says how many bytes are there -- so a
    // peer that omits the '=' is read rather than refused.
    const auto decoded = base64_decode("Zm9vYg", 8);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().view().as_string_view(), "foob");
}

TEST(Base64Test, SkipsWhitespaceAFoldedHeaderLeaves) {
    const auto decoded = base64_decode("Zm9v YmFy", 8);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded.value().view().as_string_view(), "foobar");
    const auto tabbed = base64_decode("Zm9v\tYmFy", 8);
    ASSERT_TRUE(tabbed.has_value());
    EXPECT_EQ(tabbed.value().view().as_string_view(), "foobar");
}

TEST(Base64Test, RefusesWhatIsNotBase64) {
    // A character outside the alphabet is not a value this reader guesses at.
    EXPECT_EQ(base64_decode("Zm9v!", 8).error(), ErrorCode::INVALID_ARGUMENT);
    // One symbol carries six bits, which is not a byte.
    EXPECT_EQ(base64_decode("Zm9vY", 8).error(), ErrorCode::INVALID_ARGUMENT);
    // Padding that does not match the symbol count, in both directions.
    EXPECT_EQ(base64_decode("Zg=", 8).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(base64_decode("Zg===", 8).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(base64_decode("Zm9v=", 8).error(), ErrorCode::INVALID_ARGUMENT);
    // Data after the padding.
    EXPECT_EQ(base64_decode("Zg==Zg==", 8).error(), ErrorCode::INVALID_ARGUMENT);
    // The leftover bits of a short group must be zero, or one value decodes to more than one
    // byte string and "canonical base64" stops meaning anything.
    EXPECT_EQ(base64_decode("Zh==", 8).error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(Base64Test, ObeysTheBoundTheCallerGaveIt) {
    // "foobar" is six bytes; five is not enough and the reader says so instead of allocating.
    EXPECT_EQ(base64_decode("Zm9vYmFy", 5).error(), ErrorCode::LIMIT_EXCEEDED);
    const auto exact = base64_decode("Zm9vYmFy", 6);
    ASSERT_TRUE(exact.has_value());
    EXPECT_EQ(exact.value().view().as_string_view(), "foobar");
    // An empty value decodes to nothing under any bound, including zero.
    const auto empty = base64_decode("", 0);
    ASSERT_TRUE(empty.has_value());
    EXPECT_EQ(empty.value().size(), 0U);
}

}  // namespace
