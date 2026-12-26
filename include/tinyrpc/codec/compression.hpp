#ifndef TINYRPC_CODEC_COMPRESSION_HPP
#define TINYRPC_CODEC_COMPRESSION_HPP

#include <cstddef>
#include <cstdint>
#include <optional>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::codec {

// Payload compression, as a seam rather than as a dependency.
//
// The core library is header only and links nothing, so the compressor lives
// behind this interface: the codec decides *when* a payload travels compressed
// (the flag on the frame, the threshold below), and an implementation decides
// *how*. `tinyrpc/compress/internal/zstd_compressor.hpp` is the one shipped today; it is a
// small compiled library that links zstd statically, and a build that does not
// want it simply never installs a compressor.
//
// Contract:
//   * compress() writes a self-contained block into `output`, replacing what was
//     there, and reports INVALID_ARGUMENT for an empty input (an empty payload is
//     never worth a compressor call).
//   * decompress() writes the original bytes into `output` and refuses with
//     LIMIT_EXCEEDED when the block claims more than `bound` bytes. The bound is
//     the receiver's, not the sender's, so a peer cannot make one frame allocate
//     an arbitrary amount of memory.
//   * Both refuse a malformed block with MALFORMED_FRAME rather than with a
//     library specific code: the caller only has one sensible reaction, which is
//     to drop the frame and with it the connection.
class Compressor {
public:
    Compressor(const Compressor&) = delete;
    Compressor& operator=(const Compressor&) = delete;
    virtual ~Compressor() = default;

    virtual Expected<void> compress(BufferView input, Buffer& output) const = 0;
    virtual Expected<void> decompress(BufferView input, std::size_t bound,
                                      Buffer& output) const = 0;

    // The size the block says it will expand to, read from the block's own header without
    // inflating anything. Nullopt means the block carries no such declaration, and then the
    // only way to learn the size is to inflate it under a bound.
    //
    // It is a claim, not a fact: a peer writes whatever it likes there. It is still worth
    // having because decompress() enforces it as a hard bound - an output that does not stop
    // at the declared size is a MALFORMED_FRAME - so a caller may charge the budget or refuse
    // the frame on this number before spending the work.
    virtual std::optional<std::size_t> declared_size(BufferView input) const noexcept = 0;

    // The feature bit this implementation stands for, advertised in the PING that
    // opens a connection. One bit per algorithm, so a build that later ships a
    // second one can offer both.
    virtual std::uint32_t feature() const noexcept = 0;

    // The suffix a file holding one of this codec's blocks should carry, dot included (".gz").
    // The frame path never needs it -- a wire block carries its algorithm in the frame header --
    // but anything that writes a block to disk does, and a reader that finds ".gz" on a log
    // generation should be able to trust it.
    virtual std::string_view suffix() const noexcept = 0;

protected:
    Compressor() = default;
};

}  // namespace tinyrpc::codec

#endif  // TINYRPC_CODEC_COMPRESSION_HPP
