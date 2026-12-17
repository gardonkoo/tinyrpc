#ifndef TINYRPC_CODEC_ENDIAN_HPP
#define TINYRPC_CODEC_ENDIAN_HPP

#include <cstdint>

namespace tinyrpc::codec::internal {

// Fixed width little endian load/store helpers.
//
// All accesses are byte wise, so unaligned pointers are safe and no host
// endianness assumption leaks into the protocol.

inline std::uint16_t load_u16_le(const std::uint8_t* data) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[0]) |
                                      (static_cast<std::uint16_t>(data[1]) << 8));
}

inline std::uint32_t load_u32_le(const std::uint8_t* data) noexcept {
    return static_cast<std::uint32_t>(data[0]) | (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

inline std::uint64_t load_u64_le(const std::uint8_t* data) noexcept {
    return static_cast<std::uint64_t>(load_u32_le(data)) |
           (static_cast<std::uint64_t>(load_u32_le(data + 4)) << 32);
}

inline void store_u16_le(std::uint8_t* data, std::uint16_t value) noexcept {
    data[0] = static_cast<std::uint8_t>(value & 0xFFU);
    data[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
}

inline void store_u32_le(std::uint8_t* data, std::uint32_t value) noexcept {
    data[0] = static_cast<std::uint8_t>(value & 0xFFU);
    data[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFU);
    data[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFU);
    data[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFU);
}

inline void store_u64_le(std::uint8_t* data, std::uint64_t value) noexcept {
    store_u32_le(data, static_cast<std::uint32_t>(value & 0xFFFFFFFFULL));
    store_u32_le(data + 4, static_cast<std::uint32_t>((value >> 32) & 0xFFFFFFFFULL));
}

}  // namespace tinyrpc::codec::internal

#endif  // TINYRPC_CODEC_ENDIAN_HPP
