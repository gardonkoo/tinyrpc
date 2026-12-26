#include "tinyrpc/compress/internal/lz4_compressor.hpp"

#include <lz4.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/internal/endian.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::compress::internal {
namespace {

// The only translation unit that sees <lz4.h>.
class Lz4Compressor final : public codec::Compressor {
public:
    explicit Lz4Compressor(int level) : acceleration_(clamp_level(level)) {}

    Expected<void> compress(BufferView input, Buffer& output) const override {
        if (input.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (input.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const int bound = LZ4_compressBound(static_cast<int>(input.size()));
        if (bound <= 0 ||
            static_cast<std::size_t>(bound) + RPC_LZ4_SIZE_PREFIX > RPC_FRAME_MAX_TOTAL_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }

        output.clear();
        const MutableBufferView room =
            output.writable(RPC_LZ4_SIZE_PREFIX + static_cast<std::size_t>(bound));
        // The block format carries no size of its own, so the prefix is what lets the reader
        // refuse an over-large payload before it allocates anything.
        ::tinyrpc::codec::internal::store_u32_le(room.data(),
                                                 static_cast<std::uint32_t>(input.size()));
        const int written =
            LZ4_compress_fast(reinterpret_cast<const char*>(input.data()),
                              reinterpret_cast<char*>(room.data() + RPC_LZ4_SIZE_PREFIX),
                              static_cast<int>(input.size()), bound, acceleration_);
        if (written <= 0) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(RPC_LZ4_SIZE_PREFIX + static_cast<std::size_t>(written));
        return make_ok();
    }

    Expected<void> decompress(BufferView input, std::size_t bound, Buffer& output) const override {
        if (input.size() <= RPC_LZ4_SIZE_PREFIX) {
            return ErrorCode::MALFORMED_FRAME;
        }
        const std::uint32_t declared = ::tinyrpc::codec::internal::load_u32_le(input.data());
        if (declared == 0) {
            // An empty payload is never compressed in the first place, so a zero here means
            // the prefix is not one this sender wrote.
            return ErrorCode::MALFORMED_FRAME;
        }
        if (declared > bound) {
            return ErrorCode::LIMIT_EXCEEDED;
        }

        output.clear();
        const MutableBufferView room = output.writable(declared);
        const std::size_t compressed = input.size() - RPC_LZ4_SIZE_PREFIX;
        if (compressed > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return ErrorCode::MALFORMED_FRAME;
        }
        const int produced =
            LZ4_decompress_safe(reinterpret_cast<const char*>(input.data() + RPC_LZ4_SIZE_PREFIX),
                                reinterpret_cast<char*>(room.data()), static_cast<int>(compressed),
                                static_cast<int>(declared));
        if (produced < 0) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        // The prefix said how many bytes there are; a block that produces any other count is
        // not the block it claims to be, even when the decoder was happy with it.
        if (static_cast<std::uint32_t>(produced) != declared) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(declared);
        return make_ok();
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        if (input.size() <= RPC_LZ4_SIZE_PREFIX) {
            return std::nullopt;
        }
        const std::uint32_t declared = ::tinyrpc::codec::internal::load_u32_le(input.data());
        if (declared == 0) {
            // An empty payload is never compressed, so a zero means the prefix is not ours.
            return std::nullopt;
        }
        return static_cast<std::size_t>(declared);
    }

    std::uint32_t feature() const noexcept override { return RPC_FEATURE_LZ4_COMPRESSION; }

    std::string_view suffix() const noexcept override { return ".lz4"; }

private:
    static int clamp_level(int level) noexcept {
        if (level < RPC_LZ4_LEVEL_MIN) {
            return RPC_LZ4_LEVEL_MIN;
        }
        if (level > RPC_LZ4_LEVEL_MAX) {
            return RPC_LZ4_LEVEL_MAX;
        }
        return level;
    }

    int acceleration_;
};

}  // namespace

std::shared_ptr<const codec::Compressor> make_lz4_compressor(int level) {
    return std::make_shared<const Lz4Compressor>(level);
}

}  // namespace tinyrpc::compress::internal
