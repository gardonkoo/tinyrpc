#ifndef TINYRPC_CODEC_INTERNAL_CRC32_HPP
#define TINYRPC_CODEC_INTERNAL_CRC32_HPP

#include <array>
#include <cstddef>
#include <cstdint>

namespace tinyrpc::codec::internal {

// CRC-32 as zlib, gzip and PNG compute it: reflected, polynomial 0xEDB88320, initial value
// 0xFFFFFFFF with a final inversion of the result. The frame checksum is the only user.
//
// Slicing by eight, so eight bytes cost eight table lookups in parallel instead of eight
// dependent ones: the byte-at-a-time loop is dominated by the latency of the next lookup
// waiting for the previous result, and on a frame every reply pays for it. Eight eight-bit
// tables are eight kilobytes of read-only data, built by the compiler from the generator
// below.
inline constexpr std::array<std::array<std::uint32_t, 256>, 8> make_crc32_tables() noexcept {
    std::array<std::array<std::uint32_t, 256>, 8> tables{};
    for (std::uint32_t index = 0; index < 256U; ++index) {
        std::uint32_t value = index;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0U ? (value >> 1U) ^ 0xEDB88320U : value >> 1U;
        }
        tables[0][index] = value;
    }
    for (std::size_t slice = 1; slice < tables.size(); ++slice) {
        for (std::uint32_t index = 0; index < 256U; ++index) {
            const std::uint32_t previous = tables[slice - 1][index];
            tables[slice][index] = (previous >> 8U) ^ tables[0][previous & 0xFFU];
        }
    }
    return tables;
}

inline constexpr std::array<std::array<std::uint32_t, 256>, 8> crc32_tables = make_crc32_tables();

// Feeds `size` bytes into a running CRC. Start with 0 and feed the runs of one frame in
// order; the pre- and post-inversion live in this function, so the value returned by the last
// run is the final CRC and an intermediate value is only good for feeding the next run.
inline std::uint32_t crc32_update(std::uint32_t crc, const void* data, std::size_t size) noexcept {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t value = ~crc;
    while (size >= 8U) {
        // Assembled from bytes rather than loaded as a word, so the result does not depend on
        // the byte order of the host.
        const std::uint32_t low = static_cast<std::uint32_t>(bytes[0]) |
                                  (static_cast<std::uint32_t>(bytes[1]) << 8U) |
                                  (static_cast<std::uint32_t>(bytes[2]) << 16U) |
                                  (static_cast<std::uint32_t>(bytes[3]) << 24U);
        value ^= low;
        value = crc32_tables[7][value & 0xFFU] ^ crc32_tables[6][(value >> 8U) & 0xFFU] ^
                crc32_tables[5][(value >> 16U) & 0xFFU] ^ crc32_tables[4][(value >> 24U) & 0xFFU] ^
                crc32_tables[3][bytes[4]] ^ crc32_tables[2][bytes[5]] ^ crc32_tables[1][bytes[6]] ^
                crc32_tables[0][bytes[7]];
        bytes += 8U;
        size -= 8U;
    }
    while (size != 0U) {
        value = crc32_tables[0][(value ^ *bytes) & 0xFFU] ^ (value >> 8U);
        ++bytes;
        --size;
    }
    return ~value;
}

// CRC-32 of one contiguous run.
inline std::uint32_t crc32(const void* data, std::size_t size) noexcept {
    return crc32_update(0U, data, size);
}

}  // namespace tinyrpc::codec::internal

#endif  // TINYRPC_CODEC_INTERNAL_CRC32_HPP
