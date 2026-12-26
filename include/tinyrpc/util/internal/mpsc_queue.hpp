#ifndef TINYRPC_UTIL_MPSC_QUEUE_HPP
#define TINYRPC_UTIL_MPSC_QUEUE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace tinyrpc::util::internal {

// Rounds value up to the next power of two, with a floor of 64 slots.
inline std::size_t round_up_power_of_two(std::size_t value) noexcept {
    std::size_t result = 64;
    while (result < value) {
        result <<= 1;
    }
    return result;
}

// Bounded multi-producer single-consumer queue.
//
// Every slot carries a sequence number, so a producer claims a slot with one
// CAS and the single consumer publishes it back by stamping position +
// capacity. Producers never take a lock; a full queue makes try_push return
// false and leaves the caller in charge of back pressure (block, reject, drop).
//
// "Single consumer" here means one pop in flight at a time, not one thread ever:
// try_pop advances dequeue_position_ with a plain store, so two pops that overlap
// can both take the same slot and one entry goes missing. The caller serialises
// pops -- ThreadPool does it under its state lock, which is what lets any number of
// its workers pop from one queue -- and a caller that cannot serialise them needs a
// multi-consumer queue rather than a lock here.
// T must be default constructible and movable.
template <typename T>
class MpscQueue {
public:
    explicit MpscQueue(std::size_t capacity)
        : capacity_(round_up_power_of_two(capacity)),
          mask_(capacity_ - 1),
          slots_(std::make_unique<Slot[]>(capacity_)) {
        for (std::size_t index = 0; index < capacity_; ++index) {
            slots_[index].sequence.store(index, std::memory_order_relaxed);
        }
    }

    MpscQueue(const MpscQueue&) = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;
    MpscQueue(MpscQueue&&) = delete;
    MpscQueue& operator=(MpscQueue&&) = delete;

    bool try_push(T&& value) noexcept {
        std::size_t position = enqueue_position_.load(std::memory_order_relaxed);
        for (;;) {
            Slot& slot = slots_[position & mask_];
            const std::size_t sequence = slot.sequence.load(std::memory_order_acquire);
            const auto difference =
                static_cast<std::intptr_t>(sequence) - static_cast<std::intptr_t>(position);
            if (difference == 0) {
                if (enqueue_position_.compare_exchange_weak(position, position + 1,
                                                            std::memory_order_relaxed)) {
                    slot.value = std::move(value);
                    slot.sequence.store(position + 1, std::memory_order_release);
                    return true;
                }
            } else if (difference < 0) {
                return false;
            } else {
                position = enqueue_position_.load(std::memory_order_relaxed);
            }
        }
    }

    // Single consumer: pops must not overlap. See the class comment.
    bool try_pop(T& value) noexcept {
        const std::size_t position = dequeue_position_.load(std::memory_order_relaxed);
        Slot& slot = slots_[position & mask_];
        const std::size_t sequence = slot.sequence.load(std::memory_order_acquire);
        const auto difference =
            static_cast<std::intptr_t>(sequence) - static_cast<std::intptr_t>(position + 1);
        if (difference != 0) {
            return false;
        }
        dequeue_position_.store(position + 1, std::memory_order_relaxed);
        value = std::move(slot.value);
        slot.sequence.store(position + capacity_, std::memory_order_release);
        return true;
    }

    std::size_t capacity() const noexcept { return capacity_; }

private:
    struct Slot {
        std::atomic<std::size_t> sequence{0};
        T value{};
    };

    std::size_t capacity_;
    std::size_t mask_;
    std::unique_ptr<Slot[]> slots_;
    std::atomic<std::size_t> enqueue_position_{0};
    std::atomic<std::size_t> dequeue_position_{0};
};

}  // namespace tinyrpc::util::internal

#endif  // TINYRPC_UTIL_MPSC_QUEUE_HPP
