#ifndef TINYRPC_TIMER_TIMER_WHEEL_HPP
#define TINYRPC_TIMER_TIMER_WHEEL_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"

namespace tinyrpc {

// Single threaded hashed timing wheel driven by an explicit clock.
//
// The caller owns the timeline. It gives the wheel an origin with start(), then
// advances it with a monotonic millisecond timestamp, usually from one tick of the
// reactor timer. The origin is a point on that same timeline, not zero: a
// timestamp from a real monotonic clock is the right thing to pass somewhere, and
// there is no base to subtract outside -- a wheel that assumed zero fired whatever
// it had armed the moment a clock that does not start at zero first advanced it.
// Delays longer than one wheel round are carried over: entries whose deadline has
// not been reached are put back into their slot and fire on a later round.
// Callbacks may schedule or cancel timers, so a slot is moved out and processed
// after every other entry is detached.
class TimerWheel {
public:
    using TimerCallback = std::function<void()>;

    explicit TimerWheel(std::size_t slot_count = TIMER_WHEEL_SLOT_COUNT,
                        std::uint32_t tick_ms = TIMER_WHEEL_TICK_MS)
        : slots_(slot_count == 0 ? 1 : slot_count), tick_ms_(tick_ms == 0 ? 1 : tick_ms) {}

    TimerWheel(const TimerWheel&) = delete;
    TimerWheel& operator=(const TimerWheel&) = delete;

    // Gives the wheel its origin, in the timeline advance() will be called with. The origin is
    // taken once: a second call leaves it alone, because re-anchoring would strand every
    // deadline that was measured from the first one -- which is what lets a wheel outlive a
    // stop and a start of the owner, with its clock still running where the deadlines expect.
    void start(std::uint64_t now_ms) {
        if (started_) {
            return;
        }
        started_ = true;
        now_ms_ = now_ms;
        last_tick_ = now_ms / tick_ms_;
    }

    // Schedules callback delay_ms from the last advanced timestamp. Returns 0 when the wheel
    // has no origin yet: a delay has nothing to be relative to, and 0 is the answer cancel()
    // already reads as "nothing was armed".
    std::uint64_t schedule(std::uint32_t delay_ms, TimerCallback callback) {
        if (!started_) {
            return 0;
        }
        const std::uint64_t id = next_id_++;
        auto entry = std::make_shared<Entry>();
        entry->id = id;
        entry->deadline_ms = now_ms_ + delay_ms;
        entry->callback = std::move(callback);

        const std::size_t slot = slot_of(entry->deadline_ms);
        slots_[slot].push_back(entry);
        active_.emplace(id, std::move(entry));
        ++scheduled_;
        return id;
    }

    // Cancels a pending timer; firing timers are unaffected.
    bool cancel(std::uint64_t id) {
        const auto iterator = active_.find(id);
        if (iterator == active_.end()) {
            return false;
        }
        iterator->second->cancelled = true;
        active_.erase(iterator);
        ++cancelled_;
        return true;
    }

    // Advances to now_ms and fires every expired timer. Returns how many ran.
    //
    // An advance before start() is the origin: it is the first timestamp this wheel is given,
    // so nothing can be measured against it and nothing is due.
    std::size_t advance(std::uint64_t now_ms) {
        if (!started_) {
            start(now_ms);
            return 0;
        }
        if (now_ms <= now_ms_) {
            return 0;
        }
        now_ms_ = now_ms;
        const std::uint64_t target_tick = now_ms / tick_ms_;
        std::uint64_t steps = target_tick > last_tick_ ? target_tick - last_tick_ : 0;
        if (steps > slots_.size()) {
            steps = slots_.size();
        }

        std::size_t fired = 0;
        if (steps == slots_.size()) {
            // A jump of at least one full round scans every slot exactly once,
            // so expired entries cannot be stranded behind the target tick.
            for (std::size_t slot = 0; slot < slots_.size(); ++slot) {
                fired += scan_slot(slot);
            }
        } else {
            for (std::uint64_t step = 0; step < steps; ++step) {
                // Scan the slot that is being left behind as well as the one the
                // clock is entering: a deadline in the middle of the elapsed
                // span lives in the former and must not wait a full round.
                fired += scan_slot(slot_of((last_tick_ + step) * tick_ms_));
                fired += scan_slot(slot_of((last_tick_ + step + 1) * tick_ms_));
            }
        }
        if (target_tick > last_tick_) {
            last_tick_ = target_tick;
        }

        // Deadlines do not have to sit on tick boundaries, so the slot covering
        // now is rescanned once: entries put back a moment ago may be due now.
        fired += scan_slot(slot_of(now_ms));
        fired_ += fired;
        return fired;
    }

    std::size_t size() const noexcept { return active_.size(); }

    // Drops every pending timer without running callbacks.
    void clear() noexcept {
        for (auto& slot : slots_) {
            slot.clear();
        }
        active_.clear();
    }

    std::uint64_t scheduled_count() const noexcept { return scheduled_; }

    std::uint64_t fired_count() const noexcept { return fired_; }

    std::uint64_t cancelled_count() const noexcept { return cancelled_; }

    std::uint64_t now_ms() const noexcept { return now_ms_; }

private:
    struct Entry {
        std::uint64_t id = 0;
        std::uint64_t deadline_ms = 0;
        TimerCallback callback;
        bool cancelled = false;
    };

    std::size_t slot_of(std::uint64_t timestamp_ms) const noexcept {
        return static_cast<std::size_t>((timestamp_ms / tick_ms_) % slots_.size());
    }

    std::size_t scan_slot(std::size_t slot) {
        if (slots_[slot].empty()) {
            return 0;
        }
        std::deque<std::shared_ptr<Entry>> bucket;
        bucket.swap(slots_[slot]);

        std::size_t fired = 0;
        for (auto& entry : bucket) {
            if (entry->cancelled) {
                continue;
            }
            if (entry->deadline_ms > now_ms_) {
                // Due on a later round; keep it in its slot.
                slots_[slot].push_back(std::move(entry));
                continue;
            }
            active_.erase(entry->id);
            if (entry->callback) {
                const TimerCallback callback = std::move(entry->callback);
                callback();
                ++fired;
            }
        }
        return fired;
    }

    std::vector<std::deque<std::shared_ptr<Entry>>> slots_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Entry>> active_;
    std::uint32_t tick_ms_ = TIMER_WHEEL_TICK_MS;
    bool started_ = false;
    std::uint64_t now_ms_ = 0;
    std::uint64_t last_tick_ = 0;
    std::uint64_t next_id_ = 1;
    std::uint64_t scheduled_ = 0;
    std::uint64_t fired_ = 0;
    std::uint64_t cancelled_ = 0;
};

}  // namespace tinyrpc

#endif  // TINYRPC_TIMER_TIMER_WHEEL_HPP
