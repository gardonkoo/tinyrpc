#ifndef TINYRPC_NET_REACTOR_EVENT_LOOP_HPP
#define TINYRPC_NET_REACTOR_EVENT_LOOP_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/event_loop.hpp"
#include "tinyrpc/net/reactor.hpp"

namespace tinyrpc::net::internal {

// EventLoop facade over a POSIX readiness Reactor.
//
// The wrapped reactor still owns descriptor readiness, while this class
// translates one-shot timer requests into the reactor's timer primitive and
// removes the handler after it fires. The reactor is owned through unique_ptr so
// destroying the loop releases every descriptor without a separate close step.
class ReactorEventLoop final : public EventLoop {
public:
    explicit ReactorEventLoop(std::unique_ptr<Reactor> reactor) : reactor_(std::move(reactor)) {}

    ~ReactorEventLoop() override;

    ReactorEventLoop(const ReactorEventLoop&) = delete;
    ReactorEventLoop& operator=(const ReactorEventLoop&) = delete;

    Expected<void> open() override;

    Expected<void> run() override;

    void stop() noexcept override;

    bool running() const noexcept override;

    void post(std::function<void()> task) override;

    TimerId schedule_after(std::chrono::milliseconds delay,
                           std::function<void()> callback) override;

    void cancel_timer(TimerId id) override;

private:
    class TimerEntry;

    void retire_timer(TimerId id);

    std::unique_ptr<Reactor> reactor_;
    std::unordered_map<TimerId, std::shared_ptr<TimerEntry>> timers_;
    TimerId next_timer_id_ = 1;
};

class ReactorEventLoop::TimerEntry final : public EventHandler {
public:
    TimerEntry(ReactorEventLoop* owner, TimerId id, std::function<void()> callback)
        : owner_(owner), id_(id), callback_(std::move(callback)) {}

    TimerId id() const noexcept { return id_; }

    bool executing() const noexcept { return executing_; }

    bool handle_read() override {
        executing_ = true;
        auto callback = std::move(callback_);
        callback_ = nullptr;
        if (callback) {
            callback();
        }
        executing_ = false;
        owner_->retire_timer(id_);
        return false;
    }

    bool handle_write() override { return true; }

    void handle_error() override { owner_->retire_timer(id_); }

    NativeSocket fd() const override { return INVALID_NATIVE_SOCKET; }

private:
    ReactorEventLoop* owner_;
    TimerId id_;
    std::function<void()> callback_;
    bool executing_ = false;
};

inline ReactorEventLoop::~ReactorEventLoop() {
    if (reactor_ && reactor_->is_open()) {
        for (const auto& entry : timers_) {
            reactor_->remove_timer(entry.second.get());
        }
    }
    timers_.clear();
}

inline Expected<void> ReactorEventLoop::open() {
    if (!reactor_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return reactor_->open();
}

inline Expected<void> ReactorEventLoop::run() {
    if (!reactor_) {
        return ErrorCode::INVALID_ARGUMENT;
    }
    return reactor_->run();
}

inline void ReactorEventLoop::stop() noexcept {
    if (reactor_) {
        reactor_->stop();
    }
}

inline bool ReactorEventLoop::running() const noexcept {
    return reactor_ && reactor_->running();
}

inline void ReactorEventLoop::post(std::function<void()> task) {
    if (!reactor_ || !task) {
        return;
    }
    reactor_->post(std::move(task));
}

inline TimerId ReactorEventLoop::schedule_after(std::chrono::milliseconds delay,
                                                std::function<void()> callback) {
    if (!reactor_ || !reactor_->is_open() || !callback || delay.count() <= 0) {
        return INVALID_TIMER_ID;
    }

    const std::int64_t requested = delay.count();
    const std::int64_t maximum =
        static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max());
    const auto interval_ms = requested > maximum ? std::numeric_limits<std::uint32_t>::max()
                                                 : static_cast<std::uint32_t>(requested);

    TimerId id = next_timer_id_++;
    if (id == INVALID_TIMER_ID) {
        id = next_timer_id_++;
    }

    auto entry = std::make_shared<TimerEntry>(this, id, std::move(callback));
    if (!reactor_->add_timer(entry.get(), interval_ms).has_value()) {
        return INVALID_TIMER_ID;
    }
    timers_.emplace(id, std::move(entry));
    return id;
}

inline void ReactorEventLoop::cancel_timer(TimerId id) {
    if (id == INVALID_TIMER_ID || !reactor_) {
        return;
    }
    const auto found = timers_.find(id);
    if (found == timers_.end()) {
        return;
    }
    // A callback may cancel itself; the entry is retired after handle_read()
    // returns so the reactor never keeps a dangling handler pointer.
    if (found->second->executing()) {
        return;
    }
    if (reactor_->is_open()) {
        reactor_->remove_timer(found->second.get());
    }
    timers_.erase(found);
}

inline void ReactorEventLoop::retire_timer(TimerId id) {
    if (!reactor_ || !reactor_->is_open()) {
        timers_.erase(id);
        return;
    }
    reactor_->post([this, id] { timers_.erase(id); });
}

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_REACTOR_EVENT_LOOP_HPP