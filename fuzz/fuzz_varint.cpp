#include <cstddef>
#include <cstdint>

#include "tinyrpc/codec/varint.hpp"
#include "tinyrpc/util/buffer_view.hpp"

// Fuzz entry point for the varint / ZigZag / length prefixed decoders.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const tinyrpc::BufferView input(data, size);

    std::uint64_t unsigned_value = 0;
    const auto decoded = tinyrpc::codec::decode_varint(input, unsigned_value);
    if (decoded) {
        tinyrpc::BufferView field;
        (void)tinyrpc::codec::decode_length_prefixed(input, 4096, field);

        std::int32_t signed32 = 0;
        (void)tinyrpc::codec::decode_sint32(input, signed32);

        std::int64_t signed64 = 0;
        (void)tinyrpc::codec::decode_sint64(input, signed64);
    }
    return 0;
}
