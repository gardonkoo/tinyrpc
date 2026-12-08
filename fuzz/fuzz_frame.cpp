#include <cstddef>
#include <cstdint>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

// Fuzz entry point for frame header and frame body decoding. Every accepted
// frame is re-encoded so the encoder is exercised with hostile field values.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const tinyrpc::BufferView input(data, size);

    const auto header = tinyrpc::codec::decode_frame_header(input);
    if (!header) {
        return 0;
    }

    const auto frame = tinyrpc::codec::decode_frame(input);
    if (!frame) {
        return 0;
    }

    tinyrpc::Buffer reencoded;
    (void)tinyrpc::codec::encode_frame(frame.value().header, frame.value().service_name,
                                       frame.value().method_name, frame.value().payload, reencoded);
    return 0;
}
