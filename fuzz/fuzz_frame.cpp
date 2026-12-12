#include <cstddef>
#include <cstdint>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

// Fuzz entry point for frame header and frame body decoding. Every accepted
// frame is re-encoded so the encoder is exercised with hostile field values, and the
// body is decoded twice: once at the library metadata bound and once under a bound four
// times tighter, because the bound is a parameter of the decode rather than a property
// of the build and both verdicts have to survive hostile input.
extern "C" int tinyrpc_fuzz_one_input(const std::uint8_t* data, std::size_t size) {
    const tinyrpc::BufferView input(data, size);

    const auto header = tinyrpc::codec::decode_frame_header(input);
    if (!header) {
        return 0;
    }

    (void)tinyrpc::codec::decode_frame(header.value(), input, tinyrpc::RPC_METADATA_MAX_SIZE / 4);

    const auto frame = tinyrpc::codec::decode_frame(input);
    if (!frame) {
        return 0;
    }

    tinyrpc::Buffer reencoded;
    (void)tinyrpc::codec::encode_frame(frame.value().header, frame.value().service_name,
                                       frame.value().method_name, frame.value().payload, reencoded);
    return 0;
}
