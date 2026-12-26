#include "tinyrpc/compress/internal/gzip_compressor.hpp"

#include <zlib.h>

#include <cstddef>
#include <cstdint>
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

// Closes the z_stream on every exit, including the early returns below: a deflateInit2 or
// inflateInit2 that succeeds owns an allocation that only *_end releases.
class StreamGuard {
public:
    explicit StreamGuard(z_stream& stream) noexcept : stream_(stream) {}
    StreamGuard(const StreamGuard&) = delete;
    StreamGuard& operator=(const StreamGuard&) = delete;

    ~StreamGuard() {
        if (deflate_end_) {
            (void)deflateEnd(&stream_);
        } else {
            (void)inflateEnd(&stream_);
        }
    }

    void own_deflate() noexcept { deflate_end_ = true; }

private:
    z_stream& stream_;
    bool deflate_end_ = false;
};

// The only translation unit that sees <zlib.h>. Everything above it talks to
// codec::Compressor, so the header-only core keeps its promise.
class GzipCompressor final : public codec::Compressor {
public:
    explicit GzipCompressor(int level) : level_(clamp_level(level)) {}

    Expected<void> compress(BufferView input, Buffer& output) const override {
        if (input.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        z_stream stream{};
        // 15 window bits plus 16 selects the gzip wrapper rather than raw deflate or the
        // zlib wrapper, so the block is what its name says it is.
        if (deflateInit2(&stream, level_, Z_DEFLATED, RPC_GZIP_WINDOW_BITS + 16, 8,
                         Z_DEFAULT_STRATEGY) != Z_OK) {
            return ErrorCode::MALFORMED_FRAME;
        }
        StreamGuard guard(stream);
        guard.own_deflate();

        const std::size_t bound = deflateBound(&stream, static_cast<uLong>(input.size()));
        if (bound > RPC_FRAME_MAX_TOTAL_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        output.clear();
        const MutableBufferView room = output.writable(bound);
        // zlib's stream predates const correctness and never writes through next_in, so
        // handing it the read-only view keeps one cast in this file instead of one copy.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        stream.next_in = const_cast<Bytef*>(input.data());
        stream.avail_in = static_cast<uInt>(input.size());
        stream.next_out = room.data();
        stream.avail_out = static_cast<uInt>(room.size());

        // One Z_FINISH call is enough because the output region is deflateBound() bytes,
        // which is the documented upper bound of what this input can expand to.
        const int status = deflate(&stream, Z_FINISH);
        const std::size_t written = room.size() - stream.avail_out;
        if (status != Z_STREAM_END) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(written);
        return make_ok();
    }

    Expected<void> decompress(BufferView input, std::size_t bound, Buffer& output) const override {
        if (input.empty() || bound == 0) {
            return ErrorCode::MALFORMED_FRAME;
        }

        z_stream stream{};
        // 32 on top of the window bits means "accept gzip or zlib framing", which keeps a
        // capture from a peer that wrapped it the other way readable.
        if (inflateInit2(&stream, RPC_GZIP_WINDOW_BITS + 32) != Z_OK) {
            return ErrorCode::MALFORMED_FRAME;
        }
        StreamGuard guard(stream);

        output.clear();
        const MutableBufferView room = output.writable(bound);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        stream.next_in = const_cast<Bytef*>(input.data());
        stream.avail_in = static_cast<uInt>(input.size());
        stream.next_out = room.data();
        stream.avail_out = static_cast<uInt>(room.size());

        const int status = inflate(&stream, Z_FINISH);
        const std::size_t written = room.size() - stream.avail_out;
        if (status == Z_BUF_ERROR || (status == Z_OK && stream.avail_out == 0)) {
            // The receiver's bound ran out before the stream ended: refuse rather than grow
            // the allocation to whatever the peer asked for.
            output.clear();
            return ErrorCode::LIMIT_EXCEEDED;
        }
        if (status != Z_STREAM_END) {
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        if (stream.avail_in != 0) {
            // Bytes after the end of the member: a second member, or junk. Both mean the
            // block is not the one the sender claims to have written.
            output.clear();
            return ErrorCode::MALFORMED_FRAME;
        }
        output.commit(written);
        return make_ok();
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        // ISIZE, the last four bytes of the trailer, is the uncompressed size modulo 2^32. The
        // block is whole by the time this is asked, and the smallest legal member is a ten byte
        // header plus an eight byte trailer. A member that lies here is caught by zlib itself,
        // which checks both the CRC and this field at Z_STREAM_END.
        if (input.size() < 18U) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(
            ::tinyrpc::codec::internal::load_u32_le(input.data() + input.size() - 4U));
    }

    std::uint32_t feature() const noexcept override { return RPC_FEATURE_GZIP_COMPRESSION; }

    std::string_view suffix() const noexcept override { return ".gz"; }

private:
    static int clamp_level(int level) noexcept {
        if (level < RPC_GZIP_LEVEL_MIN) {
            return RPC_GZIP_LEVEL_MIN;
        }
        if (level > RPC_GZIP_LEVEL_MAX) {
            return RPC_GZIP_LEVEL_MAX;
        }
        return level;
    }

    int level_;
};

}  // namespace

std::shared_ptr<const codec::Compressor> make_gzip_compressor(int level) {
    return std::make_shared<const GzipCompressor>(level);
}

}  // namespace tinyrpc::compress::internal
