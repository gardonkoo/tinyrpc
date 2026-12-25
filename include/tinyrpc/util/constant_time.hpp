#ifndef TINYRPC_UTIL_CONSTANT_TIME_HPP
#define TINYRPC_UTIL_CONSTANT_TIME_HPP

#include <cstddef>
#include <string_view>

namespace tinyrpc {

// Compares two byte strings without an early exit, so how long the comparison runs does
// not depend on how many leading bytes match. That is what a secret comparison needs: a
// memcmp() that returns at the first differing byte tells an attacker how much of a guess
// was right, one measurement at a time.
//
// The length still leaks, deliberately: it is compared first and separately, because
// hiding it would mean scanning a length the caller chose. Token length is a deployment
// constant, not a secret.
inline bool constant_time_equal(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char difference = 0;
    for (std::size_t index = 0; index < left.size(); ++index) {
        difference |= static_cast<unsigned char>(left[index] ^ right[index]);
    }
    return difference == 0;
}

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_CONSTANT_TIME_HPP
