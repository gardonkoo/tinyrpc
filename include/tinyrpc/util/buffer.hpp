#ifndef TINYRPC_UTIL_BUFFER_HPP
#define TINYRPC_UTIL_BUFFER_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc {

// Growable byte buffer used by the encoder and by connection read/write paths.
//
// The buffer owns its storage; BufferView produced by view() stays valid until
// the buffer is modified or destroyed.
class Buffer {
public:
    Buffer() = default;

    explicit Buffer(std::size_t capacity) { bytes_.reserve(capacity); }

    explicit Buffer(BufferView view) { append(view); }

    void reserve(std::size_t capacity) { bytes_.reserve(capacity); }

    void clear() noexcept { bytes_.clear(); }

    std::uint8_t* data() noexcept { return bytes_.data(); }

    const std::uint8_t* data() const noexcept { return bytes_.data(); }

    std::size_t size() const noexcept { return bytes_.size(); }

    std::size_t capacity() const noexcept { return bytes_.capacity(); }

    bool empty() const noexcept { return bytes_.empty(); }

    void resize(std::size_t size) { bytes_.resize(size); }

    void append(const void* data, std::size_t size) {
        if (data == nullptr || size == 0) {
            return;
        }
        const auto* first = static_cast<const std::uint8_t*>(data);
        bytes_.insert(bytes_.end(), first, first + size);
    }

    void append(BufferView view) { append(view.data(), view.size()); }

    void append(std::string_view text) { append(text.data(), text.size()); }

    void append_byte(std::uint8_t byte) { bytes_.push_back(byte); }

    // Drops the first count bytes, used after a decoded frame is dispatched.
    void consume(std::size_t count) noexcept {
        if (count >= bytes_.size()) {
            bytes_.clear();
            return;
        }
        bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(count));
    }

    BufferView view() const noexcept { return BufferView(bytes_.data(), bytes_.size()); }

    std::string_view as_string_view() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(bytes_.data()), bytes_.size());
    }

    std::string to_string() const { return std::string(as_string_view()); }

private:
    std::vector<std::uint8_t> bytes_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BUFFER_HPP
