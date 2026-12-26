#ifndef TINYRPC_UTIL_BUFFER_HPP
#define TINYRPC_UTIL_BUFFER_HPP

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/detail/no_init_allocator.hpp"

namespace tinyrpc {

// Growable byte buffer used by the encoder and by the connection read/write
// paths.
//
// Two cursors describe the live region inside the storage: `begin_` is the
// first unread byte and `end_` is the first unwritten one, so the invariant is
// 0 <= begin_ <= end_ <= storage_size. Everything before `begin_` is dead
// space; it is reclaimed with one memmove only when the tail cannot take the
// next write, so consuming N frames of a pipelined burst costs O(N) instead of
// moving the remaining bytes once per frame.
//
// The storage is reference counted, and it is handed out in exactly one way:
// pin() lends the bytes to a reader that must outlive the buffer being refilled
// (a request that a worker answers while the connection keeps reading), with no
// copy. The lender stays the owner. A share is read only: the lender copies its
// live region into storage of its own before it next moves bytes a share can
// see, so the bytes under a share never change, and a write through the share
// detaches the share instead of touching the lender.
//
// Storage holds a std::vector with an allocator that default initializes, so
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
// Buffer is not thread safe; each connection owns its instances. A share may be
// read on another thread because the lender copies before it moves bytes a
// share can see, and because a pin hands out immutable bytes.
class Buffer {
public:
    Buffer() = default;

    explicit Buffer(std::size_t capacity) { reserve(capacity); }

    explicit Buffer(BufferView view) { append(view); }

    // Copies the bytes, including from a share: a copy is a value, not a second
    // owner, so two copies that write do not collide.
    Buffer(const Buffer& other) { append(other.view()); }

    Buffer& operator=(const Buffer& other) {
        if (this != &other) {
            clear();
            append(other.view());
        }
        return *this;
    }

    Buffer(Buffer&& other) noexcept
        : storage_(std::move(other.storage_)),
          begin_(other.begin_),
          end_(other.end_),
          pinned_(other.pinned_) {
        other.reset();
    }

    Buffer& operator=(Buffer&& other) noexcept {
        if (this != &other) {
            storage_ = std::move(other.storage_);
            begin_ = other.begin_;
            end_ = other.end_;
            pinned_ = other.pinned_;
            other.reset();
        }
        return *this;
    }

    // Lends `range` — a view this buffer produced — to a reader that has to live
    // past the next write. Nothing is copied: the share keeps the storage alive
    // and reads the same addresses the lender handed out. Writes through the
    // share detach first, and the lender detaches before it compacts or grows,
    // so neither side can see the other's writes.
    Buffer pin(BufferView range) const {
        Buffer share;
        if (range.empty() || storage_ == nullptr) {
            return share;
        }
        const std::uint8_t* base = storage_->bytes.data();
        const std::size_t offset = static_cast<std::size_t>(range.data() - base);
        assert(offset >= begin_ && offset + range.size() <= end_ &&
               "pin() must name bytes this buffer holds");
        share.storage_ = storage_;
        share.begin_ = offset;
        share.end_ = offset + range.size();
        share.pinned_ = true;
        return share;
    }

    // The whole live region, lent.
    Buffer pin() const { return pin(view()); }

    void reserve(std::size_t capacity) {
        if (capacity <= this->capacity()) {
            return;
        }
        if (pinned_ || shared()) {
            detach();
        }
        storage().bytes.resize(capacity);
    }

    void clear() noexcept {
        // A share names bytes inside the live region, so dropping them would let the
        // next append write where the share is reading. The cursor only moves to the
        // end; the dead prefix is reclaimed by the detach that the next write needing
        // room performs. A buffer nobody can see is simply emptied.
        if (shared()) {
            begin_ = end_;
            return;
        }
        begin_ = 0;
        end_ = 0;
    }

    // Makes room for exactly `extra` more appended bytes, reclaiming the dead
    // prefix first when that alone is enough. This is the only place that
    // reclaims: doing it eagerly on consume() moved most of the traffic a
    // second time on the pipelined path.
    void reserve_for(std::size_t extra) {
        // A share pins the bytes it names, and a lender that compacts or grows
        // would move them, so either case copies the live region into storage of
        // its own first. Writing into free tail space needs no detach: no share
        // ever names bytes past this buffer's own end.
        if (pinned_ || (shared() && capacity() - end_ < extra)) {
            detach();
        }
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

    std::uint8_t* data() noexcept {
        return storage_ == nullptr ? nullptr : storage_->bytes.data() + begin_;
    }

    const std::uint8_t* data() const noexcept {
        return storage_ == nullptr ? nullptr : storage_->bytes.data() + begin_;
    }

    std::size_t size() const noexcept { return end_ - begin_; }

    // A share reports only the bytes it holds: the room past them belongs to the
    // lender and is not this buffer's to write.
    std::size_t capacity() const noexcept {
        if (pinned_) {
            return end_;
        }
        return storage_ == nullptr ? 0 : storage_->bytes.size();
    }

    bool empty() const noexcept { return end_ == begin_; }

    // True while another Buffer reads these bytes: either this one is a share or
    // a share holds this buffer's storage.
    bool shared() const noexcept { return storage_ != nullptr && storage_.use_count() > 1; }

    // True when this buffer is a read only share taken from pin().
    bool pinned() const noexcept { return pinned_; }

    // Truncates or extends the live region. Newly exposed bytes are left
    // unspecified, matching the write-then-commit contract.
    void resize(std::size_t size) {
        if (size == 0) {
            clear();
            return;
        }
        if (size <= this->size()) {
            // Truncating leaves a share naming bytes this buffer would write next, so
            // the live region moves into storage of its own first.
            if (shared()) {
                detach();
            }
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
        // The source may be a view of this buffer, or of storage a share names: that is how
        // a caller concatenates a buffer with itself. reserve_for() can replace the storage,
        // which would leave the source dangling, and memcpy() may not take overlapping
        // regions at all. Copy into storage this buffer owns first, then append the copy.
        if (aliases_storage(data, size)) {
            Buffer copy;
            copy.reserve_for(size);
            std::memcpy(copy.storage_->bytes.data(), data, size);
            copy.end_ = size;
            append(copy.storage_->bytes.data(), size);
            return;
        }
        reserve_for(size);
        std::memcpy(storage_->bytes.data() + end_, data, size);
        end_ += size;
    }

    void append(BufferView view) { append(view.data(), view.size()); }

    void append(std::string_view text) { append(text.data(), text.size()); }

    void append_byte(std::uint8_t byte) {
        reserve_for(1);
        storage_->bytes[end_++] = byte;
    }

    // Returns a region of exactly `size` writable bytes at the tail, growing the
    // storage as needed. Use it when the caller knows how much it must write
    // (the encoder does); publish the bytes with commit().
    MutableBufferView writable(std::size_t size) {
        reserve_for(size);
        return MutableBufferView(storage().bytes.data() + end_, size);
    }

    // Returns up to `at_most` writable bytes at the tail, growing in chunks
    // while the storage is smaller than that. Use it when the caller can accept
    // a short region (a recv() into the buffer); a peer that sends one small
    // request then costs one small chunk instead of a full read buffer. Publish
    // the bytes actually written with commit().
    MutableBufferView writable_chunk(std::size_t at_most) {
        make_room(at_most);
        const std::size_t room = capacity() - end_;
        return MutableBufferView(storage().bytes.data() + end_, at_most < room ? at_most : room);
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
    struct Storage {
        std::vector<std::uint8_t, util::detail::NoInitAllocator<std::uint8_t>> bytes;
    };

    Storage& storage() {
        if (storage_ == nullptr) {
            storage_ = std::make_shared<Storage>();
        }
        return *storage_;
    }

    // True when [data, data + size) overlaps the storage this buffer reads or writes.
    // A null or empty storage owns no bytes, so nothing can alias it.
    bool aliases_storage(const void* data, std::size_t size) const noexcept {
        if (storage_ == nullptr || storage_->bytes.empty()) {
            return false;
        }
        const auto* const base = storage_->bytes.data();
        const auto* const first = static_cast<const std::uint8_t*>(data);
        const auto* const last = first + size;
        return first < base + storage_->bytes.size() && last > base;
    }

    // Makes the storage this buffer's own. A share takes its live bytes with it,
    // and a lender whose bytes a share names copies them out; a buffer nobody
    // else can see simply compacts.
#if defined(__GNUC__) && !defined(__clang__)
    // GCC 13 folds the cursors of an inlined resize() -> detach() -> compact() chain
    // into a length it concludes can be negative, then reports the copy as an
    // overflow of a size between SIZE_MAX-3 and SIZE_MAX, or as a copy that overlaps
    // itself: the destination of the detach copy is a fresh allocation, so no two
    // regions here can overlap. begin_ <= end_ is an invariant of this class and the
    // copy is bounded by that, so this is the same false-positive family frame.hpp
    // documents (GCC PR 107852). Nothing here is suppressed on clang, which compiles
    // this file clean.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Warray-bounds"
#pragma GCC diagnostic ignored "-Wrestrict"
#endif
    void detach() {
        if (!pinned_ && !shared()) {
            compact();
            return;
        }
        const std::size_t live = end_ - begin_;
        std::shared_ptr<Storage> fresh = std::make_shared<Storage>();
        if (live != 0) {
            fresh->bytes.resize(live);
            std::memcpy(fresh->bytes.data(), storage_->bytes.data() + begin_, live);
        }
        storage_ = std::move(fresh);
        begin_ = 0;
        end_ = live;
        pinned_ = false;
    }

    void reset() noexcept {
        storage_.reset();
        begin_ = 0;
        end_ = 0;
        pinned_ = false;
    }

    // Makes room for a chunked read: growth doubles the storage and always adds
    // at least BUFFER_STREAM_MIN_CHUNK, but never goes past what the caller can
    // use, so a peer that sends one small request costs a small chunk while a
    // full buffer still makes progress on the next call.
    void make_room(std::size_t at_most) {
        if (capacity() - end_ >= at_most) {
            return;
        }
        if (pinned_ || shared()) {
            detach();
        }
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
        if (begin_ == 0 || storage_ == nullptr) {
            return;
        }
        const std::size_t live = end_ - begin_;
        if (live != 0) {
            std::memmove(storage_->bytes.data(), storage_->bytes.data() + begin_, live);
        }
        begin_ = 0;
        end_ = live;
    }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

    std::shared_ptr<Storage> storage_;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    // Set on a buffer handed out by pin(): read only, and every write detaches.
    bool pinned_ = false;
};

}  // namespace tinyrpc

#endif  // TINYRPC_UTIL_BUFFER_HPP
