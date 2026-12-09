#ifndef TINYRPC_UTIL_BUFFER_HPP
#define TINYRPC_UTIL_BUFFER_HPP

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/no_init_allocator.hpp"

namespace tinyrpc {

// Growable byte buffer used by the encoder and by the connection read/write
// paths.
//
// Two cursors describe the live region inside the storage: `begin_` is the
// first unread byte and `end_` is the first unwritten one, so the invariant is
// 0 <= begin_ <= end_ <= storage_.size(). Everything before `begin_` is dead
// space; it is reclaimed with one memmove only when the tail cannot take the
// next write, so consuming N frames of a pipelined burst costs O(N) instead of
// moving the remaining bytes once per frame.
//
// Storage is a std::vector with an allocator that default initializes, so
// growth never writes zeros over bytes the caller is about to fill. Write
// accesses go through writable(), which hands out a MutableBufferView bounded
// by the current capacity, followed by commit() with the number of bytes
// actually written; the buffer never exposes a bare pointer that callers could
// write past the end of.
//
// Allocation failure follows std::vector: std::bad_alloc. Every length handed
// to the buffer has already been validated against a protocol limit, so this
// means the process is out of memory rather than the peer sent something wrong.
//
// Buffer is not thread safe; each connection owns its instances.
class Buffer {
public:
    Buffer() = default;

    explicit Buffer(std::size_t capacity) { reserve(capacity); }

    explicit Buffer(BufferView view) { append(view); }

    Buffer(const Buffer& other) { append(other.view()); }

    Buffer& operator=(const Buffer& other) {
        if (this != &other) {
            clear();
            append(other.view());
        }
        return *this;
    }

    Buffer(Buffer&& other) noexcept
        : storage_(std::move(other.storage_)), begin_(other.begin_), end_(other.end_) {
        other.begin_ = 0;
        other.end_ = 0;
        other.storage_.clear();
    }

    Buffer& operator=(Buffer&& other) noexcept {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            begin_ = other.begin_;
            end_ = other.end_;
            other.begin_ = 0;
            other.end_ = 0;
            other.storage_.clear();
        }
        return *this;
    }

    void reserve(std::size_t capacity) {
        if (capacity > storage_.size()) {
            storage_.resize(capacity);
        }
    }

    void clear() noexcept {
        begin_ = 0;
        end_ = 0;
    }

    // Makes room for exactly `extra` more appended bytes, reclaiming the dead
    // prefix first when that alone is enough. This is the only place that
    // reclaims: doing it eagerly on consume() moved most of the traffic a
    // second time on the pipelined path.
    void reserve_for(std::size_t extra) {
        if (capacity() - end_ >= extra) {
            return;
        }
        if (begin_ != 0) {
            compact();
            if (capacity() - end_ >= extra) {
                return;
            }
        }
        std::size_t target = capacity() * 2;
        if (target < BUFFER_MIN_CAPACITY) {
            target = BUFFER_MIN_CAPACITY;
        }
        if (target < end_ + extra) {
            target = end_ + extra;
        }
        reserve(target);
    }

    std::uint8_t* data() noexcept { return storage_.empty() ? nullptr : storage_.data() + begin_; }

    const std::uint8_t* data() const noexcept {
        return storage_.empty() ? nullptr : storage_.data() + begin_;
    }

    std::size_t size() const noexcept { return end_ - begin_; }

    std::size_t capacity() const noexcept { return storage_.size(); }

    bool empty() const noexcept { return end_ == begin_; }

    // Truncates or extends the live region. Newly exposed bytes are left
    // unspecified, matching the write-then-commit contract.
    void resize(std::size_t size) {
        if (size == 0) {
            clear();
            return;
        }
        if (size <= this->size()) {
            end_ = begin_ + size;
            return;
        }
        reserve_for(size - this->size());
        end_ = begin_ + size;
    }

    void append(const void* data, std::size_t size) {
        if (data == nullptr || size == 0) {
            return;
        }
        reserve_for(size);
        std::memcpy(storage_.data() + end_, data, size);
        end_ += size;
    }

    void append(BufferView view) { append(view.data(), view.size()); }

    void append(std::string_view text) { append(text.data(), text.size()); }

    void append_byte(std::uint8_t byte) {
        reserve_for(1);
        storage_[end_++] = byte;
    }

    // Returns a region of exactly `size` writable bytes at the tail, growing the
    // storage as needed. Use it when the caller knows how much it must write
    // (the encoder does); publish the bytes with commit().
    MutableBufferView writable(std::size_t size) {
        reserve_for(size);
        return MutableBufferView(storage_.data() + end_, size);
    }

    // Returns up to `at_most` writable bytes at the tail, growing in chunks
    // while the storage is smaller than that. Use it when the caller can accept
    // a short region (a recv() into the buffer); a peer that sends one small
    // request then costs one small chunk instead of a full read buffer. Publish
    // the bytes actually written with commit().
    MutableBufferView writable_chunk(std::size_t at_most) {
        make_room(at_most);
        const std::size_t room = capacity() - end_;
        return MutableBufferView(storage_.data() + end_, at_most < room ? at_most : room);
    }

    // Publishes `written` bytes obtained from writable().
    void commit(std::size_t written) noexcept {
        const std::size_t room = capacity() - end_;
        assert(written <= room && "commit() must not exceed the writable() region");
        end_ += written <= room ? written : room;
    }

    // Drops the first count bytes. Only the read cursor moves; the dead prefix
    // is reclaimed by the next write that needs the room.
    void consume(std::size_t count) noexcept {
        if (count >= size()) {
            clear();
            return;
        }
        begin_ += count;
    }

    BufferView view() const noexcept { return BufferView(data(), size()); }

    std::string_view as_string_view() const noexcept {
        if (empty()) {
            return std::string_view();
        }
        return std::string_view(reinterpret_cast<const char*>(data()), size());
    }

    std::string to_string() const { return std::string(as_string_view()); }

private:
    // Makes room for a chunked read: growth doubles the storage and always adds
    // at least BUFFER_STREAM_MIN_CHUNK, but never goes past what the caller can
    // use, so a peer that sends one small request costs a small chunk while a
    // full buffer still makes progress on the next call.
    void make_room(std::size_t at_most) {
        if (capacity() - end_ >= at_most) {
            return;
        }
        if (begin_ != 0) {
            compact();
            if (capacity() - end_ >= at_most) {
                return;
            }
        }
        const std::size_t usable = end_ + at_most;
        std::size_t target = capacity() * 2;
        if (target < end_ + BUFFER_STREAM_MIN_CHUNK) {
            target = end_ + BUFFER_STREAM_MIN_CHUNK;
        }
        if (target > usable) {
            target = usable;
        }
        reserve(target);
    }

    void compact() noexcept {
        if (begin_ == 0) {
            return;
        }
        const std::size_t live = end_ - begin_;
        if (live != 0) {
            std::memmove(storage_.data(), storage_.data() + begin_, live);
        }
        begin_ = 0;
        end_ = live;
    }

    std::vector<std::uint8_t, detail::NoInitAllocator<std::uint8_t>> storage_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
};

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BUFFER_HPP
