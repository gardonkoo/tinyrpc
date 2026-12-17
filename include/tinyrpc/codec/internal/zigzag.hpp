#ifndef TINYRPC_CODEC_ZIGZAG_HPP
#define TINYRPC_CODEC_ZIGZAG_HPP

#include <cstdint>

namespace tinyrpc::codec::internal {

// ZigZag maps signed integers onto unsigned integers so that small magnitudes
// (positive or negative) encode into short varints.
//
//   0 -> 0, -1 -> 1, 1 -> 2, -2 -> 3, 2 -> 4, ...

inline constexpr std::uint32_t zigzag_encode(std::int32_t value) noexcept {
    const std::uint32_t bits = static_cast<std::uint32_t>(value);
    return (bits << 1) ^ (0U - (bits >> 31));
}

inline constexpr std::int32_t zigzag_decode(std::uint32_t value) noexcept {
    const std::uint32_t magnitude = value >> 1;
    const std::int32_t positive = static_cast<std::int32_t>(magnitude);
    return (value & 1U) != 0U ? (-positive - 1) : positive;
}

inline constexpr std::uint64_t zigzag_encode(std::int64_t value) noexcept {
    const std::uint64_t bits = static_cast<std::uint64_t>(value);
    return (bits << 1) ^ (0ULL - (bits >> 63));
}

inline constexpr std::int64_t zigzag_decode(std::uint64_t value) noexcept {
    const std::uint64_t magnitude = value >> 1;
    const std::int64_t positive = static_cast<std::int64_t>(magnitude);
    return (value & 1ULL) != 0ULL ? (-positive - 1) : positive;
}

}  // namespace tinyrpc::codec::internal

#endif  // TINYRPC_CODEC_ZIGZAG_HPP
