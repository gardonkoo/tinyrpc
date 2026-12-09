#ifndef TINYRPC_UTIL_BUFFER_VIEW_HPP
#define TINYRPC_UTIL_BUFFER_VIEW_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace tinyrpc {

// Non-owning, immutable view over a byte range.
//
// BufferView is the zero-copy currency of the codec: frame fields, payloads and
// pool blocks are passed around as views, so decoding never copies payload data.
// The view never owns the underlying memory and must not outlive its owner.
class BufferView {
public:
    static constexpr std::size_t NPOS = static_cast<std::size_t>(-1);

    constexpr BufferView() noexcept : data_(nullptr), size_(0) {}

    constexpr BufferView(const std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size) {}

    BufferView(const void* data, std::size_t size) noexcept
        : data_(static_cast<const std::uint8_t*>(data)), size_(size) {}

    // Views a null terminated string; a null pointer yields an empty view.
    BufferView(const char* text) noexcept
        : data_(reinterpret_cast<const std::uint8_t*>(text)),
          size_(text == nullptr ? 0 : std::strlen(text)) {}

    explicit BufferView(std::string_view text) noexcept
        : data_(reinterpret_cast<const std::uint8_t*>(text.data())), size_(text.size()) {}

    constexpr const std::uint8_t* data() const noexcept { return data_; }

    constexpr std::size_t size() const noexcept { return size_; }

    constexpr bool empty() const noexcept { return size_ == 0; }

    const std::uint8_t* begin() const noexcept { return data_; }

    const std::uint8_t* end() const noexcept { return data_ == nullptr ? nullptr : data_ + size_; }

    const std::uint8_t& operator[](std::size_t index) const noexcept { return data_[index]; }

    // Returns a clamped subview; out of range offsets collapse to empty views.
    BufferView subview(std::size_t offset, std::size_t count = NPOS) const noexcept {
        if (data_ == nullptr || offset >= size_) {
            return BufferView();
        }
        const std::size_t remaining = size_ - offset;
        const std::size_t length = count < remaining ? count : remaining;
        return BufferView(data_ + offset, length);
    }

    BufferView first(std::size_t count) const noexcept { return subview(0, count); }

    BufferView drop(std::size_t count) const noexcept { return subview(count); }

    std::string_view as_string_view() const noexcept {
        if (data_ == nullptr) {
            return std::string_view();
        }
        return std::string_view(reinterpret_cast<const char*>(data_), size_);
    }

    bool equals(BufferView other) const noexcept {
        if (size_ != other.size_) {
            return false;
        }
        if (size_ == 0) {
            return true;
        }
        return std::memcmp(data_, other.data_, size_) == 0;
    }

private:
    const std::uint8_t* data_;
    std::size_t size_;
};

// Non-owning view over writable bytes; the mutable counterpart of BufferView.
//
// Buffer hands one out from writable() so callers fill memory without touching
// a raw pointer that the buffer also owns. The view is invalidated by the next
// mutation of the buffer that grows or compacts it.
class MutableBufferView {
public:
    constexpr MutableBufferView() noexcept : data_(nullptr), size_(0) {}

    constexpr MutableBufferView(std::uint8_t* data, std::size_t size) noexcept
        : data_(data), size_(size) {}

    constexpr std::uint8_t* data() const noexcept { return data_; }

    constexpr std::size_t size() const noexcept { return size_; }

    constexpr bool empty() const noexcept { return size_ == 0; }

    std::uint8_t& operator[](std::size_t index) const noexcept { return data_[index]; }

    MutableBufferView first(std::size_t count) const noexcept {
        return MutableBufferView(data_, count < size_ ? count : size_);
    }

    MutableBufferView drop(std::size_t count) const noexcept {
        if (count >= size_) {
            return MutableBufferView();
        }
        return MutableBufferView(data_ + count, size_ - count);
    }

    BufferView as_buffer_view() const noexcept { return BufferView(data_, size_); }

private:
    std::uint8_t* data_;
    std::size_t size_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BUFFER_VIEW_HPP
