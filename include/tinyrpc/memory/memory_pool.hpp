#ifndef TINYRPC_MEMORY_MEMORY_POOL_HPP
#define TINYRPC_MEMORY_MEMORY_POOL_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc {

class MemoryPool;

// RAII owner of one fixed size block borrowed from a MemoryPool.
//
// The block returns to the pool when the handle dies; release() does it early
// and reports an error when the handle (or the block) had already been released.
// Handles are movable and never copyable, so a block cannot be returned twice by
// accident through a copy.
class MemoryBlock {
public:
    MemoryBlock() noexcept = default;

    MemoryBlock(const MemoryBlock&) = delete;
    MemoryBlock& operator=(const MemoryBlock&) = delete;

    MemoryBlock(MemoryBlock&& other) noexcept
        : pool_(other.pool_), index_(other.index_), data_(other.data_) {
        other.pool_ = nullptr;
        other.data_ = nullptr;
    }

    MemoryBlock& operator=(MemoryBlock&& other) noexcept {
        if (this != &other) {
            reset();
            pool_ = other.pool_;
            index_ = other.index_;
            data_ = other.data_;
            other.pool_ = nullptr;
            other.data_ = nullptr;
        }
        return *this;
    }

    ~MemoryBlock() { reset(); }

    std::uint8_t* data() noexcept { return data_; }

    const std::uint8_t* data() const noexcept { return data_; }

    std::size_t size() const noexcept { return data_ == nullptr ? 0 : MEMORY_POOL_BLOCK_SIZE; }

    BufferView view() const noexcept { return BufferView(data_, size()); }

    explicit operator bool() const noexcept { return pool_ != nullptr; }

    // Returns the block now; a second call fails with MEMORY_POOL_INVALID_BLOCK.
    Expected<void> release();

    void reset() noexcept;

    std::size_t index() const noexcept { return index_; }

private:
    friend class MemoryPool;

    MemoryBlock(MemoryPool* pool, std::size_t index, std::uint8_t* data) noexcept
        : pool_(pool), index_(index), data_(data) {}

    MemoryPool* pool_ = nullptr;
    std::size_t index_ = 0;
    std::uint8_t* data_ = nullptr;
};

// Fixed size block pool backed by a lock-free free list.
//
// Blocks are allocated in groups so the free list only has to carry a compact
// index: the high bits select the group, the low bits the block inside it. A
// tagged head counter defeats ABA on the Treiber stack, and every block keeps a
// magic marker that detects double releases. Groups are preallocated up front
// and appended on demand until the global block cap is reached; payloads larger
// than one block must not use the pool.
class MemoryPool {
public:
    struct Options {
        std::size_t preallocated_blocks = MEMORY_POOL_PREALLOCATED_BLOCK_COUNT;
        std::size_t max_blocks = MEMORY_POOL_MAX_BLOCK_COUNT;
    };

    static constexpr std::size_t BLOCK_SIZE = MEMORY_POOL_BLOCK_SIZE;
    static constexpr std::size_t GROUP_SIZE = MEMORY_POOL_BLOCK_GROUP_SIZE;
    static constexpr std::size_t MAX_GROUP_COUNT = MEMORY_POOL_MAX_BLOCK_COUNT / GROUP_SIZE;

    static_assert(MEMORY_POOL_MAX_BLOCK_COUNT % GROUP_SIZE == 0,
                  "block cap must be a whole number of groups");
    static_assert(GROUP_SIZE <= 65536, "group size must fit the block index");

    MemoryPool() : MemoryPool(Options{}) {}

    explicit MemoryPool(Options options);

    ~MemoryPool();

    MemoryPool(const MemoryPool&) = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;

    // Borrows one block, growing the pool on first exhaustion.
    Expected<MemoryBlock> acquire();

    std::size_t block_size() const noexcept { return BLOCK_SIZE; }

    std::size_t total_block_count() const noexcept {
        return total_.load(std::memory_order_relaxed);
    }

    std::size_t free_block_count() const noexcept { return free_.load(std::memory_order_relaxed); }

    std::size_t in_use_block_count() const noexcept {
        return total_.load(std::memory_order_relaxed) - free_.load(std::memory_order_relaxed);
    }

    std::size_t max_block_count() const noexcept { return max_blocks_; }

    // Counts releases that hit a block whose marker was not "in use": double
    // releases, foreign pointers and handles outliving their pool.
    std::uint64_t invalid_release_count() const noexcept {
        return invalid_releases_.load(std::memory_order_relaxed);
    }

    std::uint64_t grow_count() const noexcept { return grows_.load(std::memory_order_relaxed); }

private:
    friend class MemoryBlock;

    struct Block {
        std::atomic<std::uint32_t> next{0};
        std::atomic<std::uint32_t> magic{0};
        alignas(64) std::uint8_t data[MEMORY_POOL_BLOCK_SIZE];
    };

    static constexpr std::uint32_t BLOCK_MAGIC_FREE = 0x46524545U;    // "FREE"
    static constexpr std::uint32_t BLOCK_MAGIC_IN_USE = 0x55534544U;  // "USED"

    static Options normalize(Options options);

    Expected<void> release_block(std::size_t index);

    // Pops one free index; returns false when the free list is drained.
    bool pop_index(std::size_t& index);

    void push_index(std::size_t index);

    // Appends one group. Returns false when the global cap is reached.
    bool grow();

    Block* block_at(std::size_t index) const {
        const std::size_t group = index / GROUP_SIZE;
        return &groups_[group][index % GROUP_SIZE];
    }

    std::size_t max_blocks_ = MEMORY_POOL_MAX_BLOCK_COUNT;
    std::mutex grow_mutex_;
    Block* groups_[MAX_GROUP_COUNT] = {};
    std::atomic<std::size_t> group_count_{0};
    std::atomic<std::uint64_t> head_{0};  // tag << 32 | (index + 1)
    std::atomic<std::size_t> total_{0};
    std::atomic<std::size_t> free_{0};
    std::atomic<std::uint64_t> invalid_releases_{0};
    std::atomic<std::uint64_t> grows_{0};
};

inline Expected<void> MemoryBlock::release() {
    if (pool_ == nullptr) {
        return ErrorCode::MEMORY_POOL_INVALID_BLOCK;
    }
    const auto result = pool_->release_block(index_);
    pool_ = nullptr;
    data_ = nullptr;
    return result;
}

inline void MemoryBlock::reset() noexcept {
    if (pool_ != nullptr) {
        (void)pool_->release_block(index_);
        pool_ = nullptr;
        data_ = nullptr;
    }
}

inline MemoryPool::Options MemoryPool::normalize(Options options) {
    if (options.max_blocks < GROUP_SIZE) {
        options.max_blocks = GROUP_SIZE;
    }
    options.max_blocks = (options.max_blocks / GROUP_SIZE) * GROUP_SIZE;
    if (options.max_blocks > MEMORY_POOL_MAX_BLOCK_COUNT) {
        options.max_blocks = MEMORY_POOL_MAX_BLOCK_COUNT;
    }
    if (options.preallocated_blocks < GROUP_SIZE) {
        options.preallocated_blocks = GROUP_SIZE;
    }
    options.preallocated_blocks =
        ((options.preallocated_blocks + GROUP_SIZE - 1) / GROUP_SIZE) * GROUP_SIZE;
    if (options.preallocated_blocks > options.max_blocks) {
        options.preallocated_blocks = options.max_blocks;
    }
    return options;
}

inline MemoryPool::MemoryPool(Options options) : max_blocks_(normalize(options).max_blocks) {
    const std::size_t groups = normalize(options).preallocated_blocks / GROUP_SIZE;
    for (std::size_t index = 0; index < groups; ++index) {
        if (!grow()) {
            break;
        }
    }
}

inline MemoryPool::~MemoryPool() {
    const std::size_t groups = group_count_.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < groups; ++index) {
        delete[] groups_[index];
    }
}

inline Expected<MemoryBlock> MemoryPool::acquire() {
    for (;;) {
        std::size_t index = 0;
        if (!pop_index(index)) {
            if (!grow()) {
                return ErrorCode::RESOURCE_EXHAUSTED;
            }
            continue;
        }

        Block* block = block_at(index);
        std::uint32_t expected = BLOCK_MAGIC_FREE;
        if (!block->magic.compare_exchange_strong(expected, BLOCK_MAGIC_IN_USE,
                                                  std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
            // The free list handed out a block that is not marked free: a
            // duplicate push. Count it, never hand the block out, and retry.
            invalid_releases_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        return MemoryBlock(this, index, block->data);
    }
}

inline Expected<void> MemoryPool::release_block(std::size_t index) {
    if (index >= total_.load(std::memory_order_acquire)) {
        invalid_releases_.fetch_add(1, std::memory_order_relaxed);
        TINYRPC_LOG_WARN("memory pool release of unknown block index=%zu", index);
        return ErrorCode::MEMORY_POOL_INVALID_BLOCK;
    }
    Block* block = block_at(index);
    std::uint32_t expected = BLOCK_MAGIC_IN_USE;
    if (!block->magic.compare_exchange_strong(expected, BLOCK_MAGIC_FREE, std::memory_order_acq_rel,
                                              std::memory_order_acquire)) {
        invalid_releases_.fetch_add(1, std::memory_order_relaxed);
        TINYRPC_LOG_WARN("memory pool detected a double release of block index=%zu", index);
        return ErrorCode::MEMORY_POOL_INVALID_BLOCK;
    }
    push_index(index);
    return make_ok();
}

inline bool MemoryPool::pop_index(std::size_t& index) {
    std::uint64_t head = head_.load(std::memory_order_acquire);
    for (;;) {
        const std::uint32_t slot = static_cast<std::uint32_t>(head);
        if (slot == 0) {
            return false;
        }
        const std::size_t candidate = static_cast<std::size_t>(slot - 1);
        Block* block = block_at(candidate);
        const std::uint32_t next = block->next.load(std::memory_order_acquire);
        const std::uint64_t tag = (head >> 32) + 1;
        const std::uint64_t desired = (tag << 32) | next;
        if (head_.compare_exchange_weak(head, desired, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
            index = candidate;
            free_.fetch_sub(1, std::memory_order_relaxed);
            return true;
        }
    }
}

inline void MemoryPool::push_index(std::size_t index) {
    Block* block = block_at(index);
    std::uint64_t head = head_.load(std::memory_order_acquire);
    for (;;) {
        const std::uint32_t slot = static_cast<std::uint32_t>(head);
        block->next.store(slot, std::memory_order_relaxed);
        const std::uint64_t tag = (head >> 32) + 1;
        const std::uint64_t desired = (tag << 32) | static_cast<std::uint32_t>(index + 1);
        if (head_.compare_exchange_weak(head, desired, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
            free_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

inline bool MemoryPool::grow() {
    std::lock_guard<std::mutex> lock(grow_mutex_);
    const std::size_t groups = group_count_.load(std::memory_order_acquire);
    if (groups >= MAX_GROUP_COUNT || groups * GROUP_SIZE >= max_blocks_) {
        return false;
    }

    Block* group = new (std::nothrow) Block[GROUP_SIZE];
    if (group == nullptr) {
        return false;
    }
    for (std::size_t offset = 0; offset < GROUP_SIZE; ++offset) {
        group[offset].next.store(0, std::memory_order_relaxed);
        group[offset].magic.store(BLOCK_MAGIC_FREE, std::memory_order_relaxed);
    }

    // Publish the group before its blocks enter the free list.
    groups_[groups] = group;
    group_count_.store(groups + 1, std::memory_order_release);
    total_.fetch_add(GROUP_SIZE, std::memory_order_relaxed);
    grows_.fetch_add(1, std::memory_order_relaxed);

    for (std::size_t offset = 0; offset < GROUP_SIZE; ++offset) {
        push_index(groups * GROUP_SIZE + offset);
    }
    TINYRPC_LOG_DEBUG("memory pool grew to %zu blocks (cap=%zu)",
                      total_.load(std::memory_order_relaxed), max_blocks_);
    return true;
}

}  // namespace tinyrpc

#endif  // TINYRPC_MEMORY_MEMORY_POOL_HPP
