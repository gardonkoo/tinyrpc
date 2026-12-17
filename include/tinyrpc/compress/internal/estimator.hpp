#ifndef TINYRPC_COMPRESS_ESTIMATOR_HPP
#define TINYRPC_COMPRESS_ESTIMATOR_HPP

#include <cstddef>
#include <cstdint>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::compress::internal {

// Decides whether a payload is worth handing to a compressor at all.
//
// A compressor call on incompressible bytes is pure cost. zstd spends microseconds per
// kilobyte and hands back a block a few bytes larger than what it was given, which the
// caller then throws away after comparing sizes; on the stream paths that comparison was
// the only check, so an encrypted field or an image reference paid the full price and
// travelled plain anyway. Payloads of that shape are common in an RPC that carries
// opaque tokens, media handles or already packed archives, so the decision belongs before
// the call rather than after it.
//
// Two cheap tests, and only one of them can ever answer "skip":
//
//   1. The payload starts with the header of a container that is already entropy coded.
//      No compressor beats the one that produced those bytes, and no sample of them tells
//      more than the first few bytes do.
//   2. A bounded sample holds almost no repeated four byte sequence. Text, JSON, protobuf
//      and columnar data repeat constantly; entropy coded data repeats at the rate copies
//      of a four byte sequence collide by accident. The sample is the leading
//      RPC_COMPRESSION_PROBE_BYTES bytes, which is where the framing, the field names and
//      the first records of a batch live.
//
// The estimator is deliberately asymmetric. Saying "compress" when the payload was
// hopeless costs CPU on a minority of calls; saying "skip" when it was compressible costs
// bandwidth on every one of them. So the repeat threshold sits far below what real
// structured data shows and far above what random bytes show.
namespace detail {

// Slots of the open addressed table the sampler hashes four byte sequences into. Small on
// purpose: the table lives on the stack of a call that is already doing expensive work,
// and the count of repeats only has to be right at the scale of a percent.
inline constexpr std::size_t ESTIMATOR_PROBE_SLOTS = 512;

inline std::uint32_t read_u32(const std::uint8_t* bytes) noexcept {
    return static_cast<std::uint32_t>(bytes[0]) | (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

inline bool starts_with(const std::uint8_t* data, std::size_t size, const std::uint8_t* magic,
                        std::size_t magic_size) noexcept {
    if (size < magic_size) {
        return false;
    }
    for (std::size_t index = 0; index < magic_size; ++index) {
        if (data[index] != magic[index]) {
            return false;
        }
    }
    return true;
}

// Heads of the containers whose body is already entropy coded. Only formats whose magic is
// at the front: a format that puts it at the end cannot be recognized without reading the
// whole payload, which is the cost this function exists to avoid.
inline bool carries_a_compressed_container(const std::uint8_t* data, std::size_t size) noexcept {
    static constexpr std::uint8_t GZIP[] = {0x1F, 0x8B};
    static constexpr std::uint8_t ZSTD[] = {0x28, 0xB5, 0x2F, 0xFD};
    static constexpr std::uint8_t LZ4_FRAME[] = {0x04, 0x22, 0x4D, 0x18};
    static constexpr std::uint8_t XZ[] = {0xFD, '7', 'z', 'X', 'Z', 0x00};
    static constexpr std::uint8_t BZIP2[] = {'B', 'Z', 'h'};
    static constexpr std::uint8_t ZIP[] = {'P', 'K', 0x03, 0x04};
    static constexpr std::uint8_t SEVEN_ZIP[] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
    static constexpr std::uint8_t RAR[] = {'R', 'a', 'r', '!'};
    static constexpr std::uint8_t PNG[] = {0x89, 'P', 'N', 'G'};
    static constexpr std::uint8_t JPEG[] = {0xFF, 0xD8, 0xFF};
    static constexpr std::uint8_t GIF[] = {'G', 'I', 'F', '8'};
    static constexpr std::uint8_t OGG[] = {'O', 'g', 'g', 'S'};
    static constexpr std::uint8_t FLAC[] = {'f', 'L', 'a', 'C'};
    static constexpr std::uint8_t MATROSKA[] = {0x1A, 0x45, 0xDF, 0xA3};
    static constexpr std::uint8_t RIFF[] = {'R', 'I', 'F', 'F'};
    static constexpr std::uint8_t WEBP[] = {'W', 'E', 'B', 'P'};
    static constexpr std::uint8_t FTYP[] = {'f', 't', 'y', 'p'};

    if (starts_with(data, size, GZIP, sizeof(GZIP)) ||
        starts_with(data, size, ZSTD, sizeof(ZSTD)) ||
        starts_with(data, size, LZ4_FRAME, sizeof(LZ4_FRAME)) ||
        starts_with(data, size, XZ, sizeof(XZ)) || starts_with(data, size, BZIP2, sizeof(BZIP2)) ||
        starts_with(data, size, ZIP, sizeof(ZIP)) ||
        starts_with(data, size, SEVEN_ZIP, sizeof(SEVEN_ZIP)) ||
        starts_with(data, size, RAR, sizeof(RAR)) || starts_with(data, size, PNG, sizeof(PNG)) ||
        starts_with(data, size, JPEG, sizeof(JPEG)) || starts_with(data, size, GIF, sizeof(GIF)) ||
        starts_with(data, size, OGG, sizeof(OGG)) || starts_with(data, size, FLAC, sizeof(FLAC)) ||
        starts_with(data, size, MATROSKA, sizeof(MATROSKA))) {
        return true;
    }
    // Two containers carry their own tag a few bytes in rather than at offset zero. The
    // whole tag is checked, not just the trailing word: "RIFF" alone is also a WAV header,
    // and PCM audio is exactly the payload a compressor can halve.
    constexpr std::size_t CONTAINER_TAG_OFFSET = 8;
    if (size > CONTAINER_TAG_OFFSET && starts_with(data, size, RIFF, sizeof(RIFF)) &&
        starts_with(data + CONTAINER_TAG_OFFSET, size - CONTAINER_TAG_OFFSET, WEBP, sizeof(WEBP))) {
        return true;
    }
    constexpr std::size_t MP4_TAG_OFFSET = 4;
    if (size > MP4_TAG_OFFSET &&
        starts_with(data + MP4_TAG_OFFSET, size - MP4_TAG_OFFSET, FTYP, sizeof(FTYP))) {
        return true;
    }
    // zlib has no distinguishing magic, only a two byte header whose first byte is the
    // deflate method and checksum flags and whose second makes the pair a multiple of 31.
    // The four legal second bytes are checked explicitly: 0x78 is 'x', a letter a text
    // payload may well start with.
    if (size < 2 || data[0] != 0x78) {
        return false;
    }
    return data[1] == 0x01 || data[1] == 0x5E || data[1] == 0x9C || data[1] == 0xDA;
}

// Counts the four byte sequences in the sample that appeared before. A sequence is
// remembered by one of ESTIMATOR_PROBE_SLOTS slots chosen from its own value; two identical
// sequences land in the same slot, and a different sequence that lands there just evicts
// it, which can only under count.
inline std::size_t repeated_four_grams(const std::uint8_t* data, std::size_t size) noexcept {
    std::uint32_t seen_key[ESTIMATOR_PROBE_SLOTS] = {};
    bool seen[ESTIMATOR_PROBE_SLOTS] = {};
    std::size_t repeats = 0;
    for (std::size_t offset = 0; offset + 4 <= size; ++offset) {
        const std::uint32_t key = read_u32(data + offset);
        const std::size_t slot = static_cast<std::size_t>((key * 2654435761U) >> 23U);
        if (seen[slot] && seen_key[slot] == key) {
            ++repeats;
        } else {
            seen[slot] = true;
            seen_key[slot] = key;
        }
    }
    return repeats;
}

}  // namespace detail

// True when the payload is worth a compressor call. Already the payload size gate: a
// payload below RPC_COMPRESSION_MIN_PAYLOAD_SIZE is never worth one, because the block
// header costs more than the run of bytes it removes.
inline bool worth_compressing(BufferView payload) noexcept {
    if (payload.size() < RPC_COMPRESSION_MIN_PAYLOAD_SIZE) {
        return false;
    }
    const std::size_t probe =
        payload.size() < RPC_COMPRESSION_PROBE_BYTES ? payload.size() : RPC_COMPRESSION_PROBE_BYTES;
    const std::uint8_t* data = payload.data();
    if (data == nullptr) {
        return false;
    }
    if (detail::carries_a_compressed_container(data, probe)) {
        return false;
    }
    const std::size_t grams = probe - 3;
    const std::size_t repeats = detail::repeated_four_grams(data, probe);
    return repeats * 100 >= grams * RPC_COMPRESSION_PROBE_REPEAT_PERCENT;
}

}  // namespace tinyrpc::compress::internal

#endif  // TINYRPC_COMPRESS_ESTIMATOR_HPP
