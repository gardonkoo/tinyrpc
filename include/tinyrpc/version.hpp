#ifndef TINYRPC_VERSION_HPP
#define TINYRPC_VERSION_HPP

#include <string_view>

// The release this header tree belongs to.
//
// These three numbers are the only place the version is written down. CMake reads
// them back out of this file to set `project(tinyrpc VERSION ...)`, so the version
// stamped into `tinyrpcConfigVersion.cmake` cannot drift from the one a program sees
// when it compiles against the headers. scripts/check_version.sh holds the changelog
// and the release tag to the same numbers.
//
// The wire protocol version is a separate thing and is not bumped by a release: see
// RPC_PROTOCOL_VERSION and RPC_FRAME_VERSION in constants.hpp. A framework release
// that only fixes bugs leaves both alone, which is what lets an old peer keep talking
// to a new one.
// clang-tidy would turn these into an enum, and it cannot be done: CMake reads them back
// out of this file as text for project(VERSION ...), and scripts/check_version.sh matches
// the line with ^#define NAME [0-9]+$ -- which is also why no `//` may follow the number.
// NOLINTBEGIN(modernize-macro-to-enum)
#define TINYRPC_VERSION_MAJOR 0
#define TINYRPC_VERSION_MINOR 9
#define TINYRPC_VERSION_PATCH 0
// NOLINTEND(modernize-macro-to-enum)

// Two levels because the usual one-level stringify expands its argument before
// pasting it, which would print the macro name instead of the number.
#define TINYRPC_DETAIL_STRINGIFY_(value) #value
#define TINYRPC_DETAIL_STRINGIFY(value) TINYRPC_DETAIL_STRINGIFY_(value)

#define TINYRPC_VERSION_STRING                                                        \
    TINYRPC_DETAIL_STRINGIFY(TINYRPC_VERSION_MAJOR)                                   \
    "." TINYRPC_DETAIL_STRINGIFY(TINYRPC_VERSION_MINOR) "." TINYRPC_DETAIL_STRINGIFY( \
        TINYRPC_VERSION_PATCH)

namespace tinyrpc {

// The library is header only, so there is no runtime state behind these: a program
// runs the version it compiled against, and a mismatch can only mean two include
// trees were mixed in one build.
inline constexpr int VERSION_MAJOR = TINYRPC_VERSION_MAJOR;
inline constexpr int VERSION_MINOR = TINYRPC_VERSION_MINOR;
inline constexpr int VERSION_PATCH = TINYRPC_VERSION_PATCH;

constexpr std::string_view version() noexcept {
    return TINYRPC_VERSION_STRING;
}

// Comparison helpers, for consumers that keep a workaround for something fixed in a
// particular release:
//   if (tinyrpc::version_before(0, 9, 0)) { /* old behavior */ }
// They are constexpr, so the branch disappears when the condition is known at compile
// time and the workaround costs nothing once it is obsolete.
constexpr bool version_before(int major, int minor, int patch = 0) noexcept {
    if (VERSION_MAJOR != major) {
        return VERSION_MAJOR < major;
    }
    if (VERSION_MINOR != minor) {
        return VERSION_MINOR < minor;
    }
    return VERSION_PATCH < patch;
}

constexpr bool version_at_least(int major, int minor, int patch = 0) noexcept {
    return !version_before(major, minor, patch);
}

}  // namespace tinyrpc

#endif  // TINYRPC_VERSION_HPP
