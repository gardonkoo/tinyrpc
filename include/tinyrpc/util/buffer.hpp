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

    void clear() noexcept {
        bytes_.clear();
        head_ = 0;
    }

    std::uint8_t* data() noexcept {
        return bytes_.empty() ? nullptr : bytes_.data() + head_;
    }

    const std::uint8_t* data() const noexcept {
        return bytes_.empty() ? nullptr : bytes_.data() + head_;
    }

    std::size_t size() const noexcept { return bytes_.size() - head_; }

    std::size_t capacity() const noexcept { return bytes_.capacity(); }

    bool empty() const noexcept { return size() == 0; }

    void resize(std::size_t size) {
        if (size == 0) {
            clear();
            return;
        }
        if (size <= this->size()) {
            bytes_.resize(head_ + size);
            return;
        }
        compact();
        bytes_.resize(size);
    }

    void append(const void* data, std::size_t size) {
        if (data == nullptr || size == 0) {
            return;
        }
        // Reclaim the consumed prefix once it dominates, so a long lived
        // receive buffer does not keep growing behind the read cursor.
        if (head_ != 0 && head_ >= bytes_.size() / 2) {
            compact();
        }
        const auto* first = static_cast<const std::uint8_t*>(data);
        bytes_.insert(bytes_.end(), first, first + size);
    }

    void append(BufferView view) { append(view.data(), view.size()); }

    void append(std::string_view text) { append(text.data(), text.size()); }

    void append_byte(std::uint8_t byte) {
        if (head_ != 0 && head_ >= bytes_.size() / 2) {
            compact();
        }
        bytes_.push_back(byte);
    }

    // Drops the first count bytes. Only advances a read cursor; the dead
    // prefix is reclaimed lazily, so consuming N frames is O(N) rather than
    // the O(N^2) memmove an erase-from-front would cost.
    void consume(std::size_t count) noexcept {
        if (count >= size()) {
            clear();
            return;
        }
        head_ += count;
        if (head_ >= bytes_.size() / 2) {
            compact();
        }
    }

    BufferView view() const noexcept { return BufferView(data(), size()); }

    std::string_view as_string_view() const noexcept {
        return std::string_view(reinterpret_cast<const char*>(data()), size());
    }

    std::string to_string() const { return std::string(as_string_view()); }

private:
    void compact() {
        if (head_ == 0) {
            return;
        }
        bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(head_));
        head_ = 0;
    }

    std::vector<std::uint8_t> bytes_;
    std::size_t head_ = 0;
};

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BUFFER_HPP
