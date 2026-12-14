#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/version.hpp"

namespace {

using tinyrpc::version;
using tinyrpc::version_at_least;
using tinyrpc::version_before;

// The macros and the accessors are two views of the same numbers, and the packaged
// version file is a third (CMake parses this header). A release that edits one and
// forgets the other is the failure this file exists to catch, so the checks below
// compare the views against each other rather than against a literal that a release
// would have to remember to update too.
TEST(VersionTest, ReportsTheNumberTheMacrosCarry) {
    const std::string expected = std::to_string(TINYRPC_VERSION_MAJOR) + "." +
                                 std::to_string(TINYRPC_VERSION_MINOR) + "." +
                                 std::to_string(TINYRPC_VERSION_PATCH);
    EXPECT_EQ(version(), expected);
    EXPECT_EQ(version(), TINYRPC_VERSION_STRING);
    EXPECT_EQ(tinyrpc::VERSION_MAJOR, TINYRPC_VERSION_MAJOR);
    EXPECT_EQ(tinyrpc::VERSION_MINOR, TINYRPC_VERSION_MINOR);
    EXPECT_EQ(tinyrpc::VERSION_PATCH, TINYRPC_VERSION_PATCH);
}

// A version with fewer than three dot separated fields is not what
// find_package(tinyrpc X.Y) and a Conan reference expect to parse.
TEST(VersionTest, HasThreeNumericFields) {
    const std::string_view text = version();
    ASSERT_FALSE(text.empty());
    std::size_t dots = 0;
    for (const char c : text) {
        if (c == '.') {
            ++dots;
            continue;
        }
        EXPECT_TRUE(c >= '0' && c <= '9') << "unexpected character in " << text;
    }
    EXPECT_EQ(dots, 2U) << text;
}

// version_before() is the whole reason the numbers are exposed: a consumer keeping a
// workaround needs the comparison to be exact at the boundary, and it has to be
// constexpr so the obsolete branch costs nothing.
TEST(VersionTest, ComparesAtTheBoundary) {
    static_assert(
        version_at_least(TINYRPC_VERSION_MAJOR, TINYRPC_VERSION_MINOR, TINYRPC_VERSION_PATCH),
        "a release is at least itself");
    static_assert(
        !version_before(TINYRPC_VERSION_MAJOR, TINYRPC_VERSION_MINOR, TINYRPC_VERSION_PATCH),
        "a release does not precede itself");
    EXPECT_TRUE(version_at_least(0, 0, 0));
    EXPECT_FALSE(version_before(0, 0, 0));
}

TEST(VersionTest, OrdersMajorBeforeMinorBeforePatch) {
    const int major = tinyrpc::VERSION_MAJOR;
    const int minor = tinyrpc::VERSION_MINOR;
    const int patch = tinyrpc::VERSION_PATCH;

    // Each of the three fields orders on its own, and the fields to its right only
    // break ties: 0.9.0 precedes 0.10.0 even though 10 > 9 numerically, and it
    // precedes 1.0.0 although the minor whispers otherwise.
    EXPECT_TRUE(version_before(major, minor, patch + 1));
    EXPECT_TRUE(version_before(major, minor + 1, 0));
    EXPECT_TRUE(version_before(major + 1, 0, 0));
    EXPECT_FALSE(version_before(major, minor, patch));
    EXPECT_FALSE(version_at_least(major, minor, patch + 1));
    // A patch level above zero still counts as the same minor: that is what makes a
    // "fixed in this patch" workaround safe to keep for the whole minor line.
    EXPECT_TRUE(version_at_least(major, minor, 0));
}

// The framework version and the wire protocol version move independently; a bug fix
// release must not claim a new protocol, and the negotiation range has to stay
// satisfiable. Bumping one without the other is legal, so this only checks they are
// both sane, not that they match.
TEST(VersionTest, LeavesTheWireProtocolVersionIndependent) {
    EXPECT_GE(tinyrpc::RPC_PROTOCOL_VERSION, 1);
    EXPECT_LE(tinyrpc::RPC_PROTOCOL_VERSION_MIN, tinyrpc::RPC_PROTOCOL_VERSION);
    EXPECT_GE(tinyrpc::RPC_PROTOCOL_VERSION_MAX, tinyrpc::RPC_PROTOCOL_VERSION);
    EXPECT_GE(tinyrpc::RPC_FRAME_VERSION, 1);
}

}  // namespace
