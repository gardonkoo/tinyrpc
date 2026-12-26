#include "tinyrpc/util/constant_time.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace {

TEST(ConstantTimeEqualTest, MatchesOnlyIdenticalBytes) {
    EXPECT_TRUE(tinyrpc::constant_time_equal("s3cr3t-token", "s3cr3t-token"));
    EXPECT_FALSE(tinyrpc::constant_time_equal("s3cr3t-token", "s3cr3t-tokeN"));
    // A difference in the first byte and a difference in the last one are both a
    // mismatch; the point of the function is that neither is cheaper to find.
    EXPECT_FALSE(tinyrpc::constant_time_equal("s3cr3t-token", "S3cr3t-token"));
    EXPECT_TRUE(tinyrpc::constant_time_equal("", ""));
}

TEST(ConstantTimeEqualTest, RefusesDifferentLengthsWithoutReadingThem) {
    EXPECT_FALSE(tinyrpc::constant_time_equal("token", "token-longer"));
    EXPECT_FALSE(tinyrpc::constant_time_equal("token-longer", "token"));
    // A prefix is not a match: the length is compared before the bytes.
    EXPECT_FALSE(tinyrpc::constant_time_equal("token", "toke"));
}

TEST(ConstantTimeEqualTest, ComparesEmbeddedNulLikeAnyOtherByte) {
    const std::string with_nul("a\0b", 3);
    const std::string with_zero("a\0c", 3);
    EXPECT_TRUE(tinyrpc::constant_time_equal(with_nul, std::string_view("a\0b", 3)));
    EXPECT_FALSE(tinyrpc::constant_time_equal(with_nul, with_zero));
}

}  // namespace
