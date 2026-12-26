#include "tinyrpc/compress/internal/zstd_compressor.hpp"

#include <zstd.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::compress::internal {
namespace {

// The only translation unit that sees <zstd.h>. Everything above it talks to
// codec::Compressor, which is why the header-only core keeps its promise.
class ZstdCompressor final : public codec::Compressor {
public:
    explicit ZstdCompressor(int level) : level_(clamp_level(level)) {}

    Expected<void> compress(BufferView input, Buffer& output) const override {
        if (input.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::size_t bound = ZSTD_compressBound(input.size());
        if (bound > RPC_FRAME_MAX_TOTAL_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        output.clear();
        const MutableBufferView room = output.writable(bound);
        const std::size_t written =
            ZSTD_compress(room.data(), room.size(), input.data(), input.size(), level_);
        if (ZSTD_isError(written) != 0U) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(written);
        return make_ok();
    }

    Expected<void> decompress(BufferView input, std::size_t bound, Buffer& output) const override {
        if (input.empty()) {
            return ErrorCode::MALFORMED_FRAME;
        }
        // The block's own header carries the decompressed size, and it is the first
        // number a hostile peer controls. Reading it before allocating turns "one
        // frame, one arbitrary allocation" into a refusal at the header.
        const unsigned long long claimed = ZSTD_getFrameContentSize(input.data(), input.size());
        if (claimed == ZSTD_CONTENTSIZE_ERROR) {
            return ErrorCode::MALFORMED_FRAME;
        }
        if (claimed != ZSTD_CONTENTSIZE_UNKNOWN) {
            if (claimed > bound) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            output.clear();
            const MutableBufferView room = output.writable(static_cast<std::size_t>(claimed));
            const std::size_t written =
                ZSTD_decompress(room.data(), room.size(), input.data(), input.size());
            if (ZSTD_isError(written) != 0U || written != claimed) {
                output.clear();
                return ErrorCode::MALFORMED_FRAME;
            }
            output.commit(written);
            return make_ok();
        }
        // A block without a declared size: decompress into the bound, and let zstd
        // stop when the output does not fit, which is the safe direction.
        output.clear();
        const MutableBufferView room = output.writable(bound);
        const std::size_t written =
            ZSTD_decompress(room.data(), room.size(), input.data(), input.size());
        if (ZSTD_isError(written) != 0U) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(written);
        return make_ok();
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        const unsigned long long claimed = ZSTD_getFrameContentSize(input.data(), input.size());
        // UNKNOWN is a block written by a streaming encoder that chose not to say; ERROR is
        // not a block at all. Neither can be charged up front, so both fall back to inflating
        // inside a bound.
        if (claimed == ZSTD_CONTENTSIZE_ERROR || claimed == ZSTD_CONTENTSIZE_UNKNOWN) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(claimed);
    }

    std::uint32_t feature() const noexcept override { return RPC_FEATURE_ZSTD_COMPRESSION; }

    std::string_view suffix() const noexcept override { return ".zst"; }

private:
    static int clamp_level(int level) noexcept {
        if (level < RPC_ZSTD_LEVEL_MIN) {
            return RPC_ZSTD_LEVEL_MIN;
        }
        if (level > RPC_ZSTD_LEVEL_MAX) {
            return RPC_ZSTD_LEVEL_MAX;
        }
        return level;
    }

    int level_;
};

}  // namespace

std::shared_ptr<const codec::Compressor> make_zstd_compressor(int level) {
    return std::make_shared<const ZstdCompressor>(level);
}

}  // namespace tinyrpc::compress::internal
