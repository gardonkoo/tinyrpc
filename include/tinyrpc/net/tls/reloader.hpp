#ifndef TINYRPC_NET_TLS_RELOADER_HPP
#define TINYRPC_NET_TLS_RELOADER_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"

namespace tinyrpc::tls {

// What one periodic re-read did.
//
// Two values, not three. A tick cannot be *refused*: the configuration it re-reads is the one
// already live, so `enabled`, `provider` and `role` cannot change and `Assembly::reload()` has
// nothing to say no to. What can happen is that the files on disk stopped being loadable, and every
// way that happens -- missing, truncated, key not matching the chain -- is the same operational
// answer: the material is wrong now, the old engine is still serving, look at the log line that
// named the file. A caller that wants to tell refusal from failure calls `Assembly::reload(next)`
// directly and reads the error code.
enum class ReloadOutcome { Ok, Failed };

inline std::string_view to_string(ReloadOutcome outcome) noexcept {
    switch (outcome) {
        case ReloadOutcome::Ok:
            return "ok";
        case ReloadOutcome::Failed:
            return "failed";
    }
    return "failed";
}

// The one counter every reload publishes, whatever asked for it.
//
// It lives here, next to the outcome it counts, so the timer, the admin route and an
// application that wires its own observer all land on the same series. Two spellings of "how
// many reloads failed" is how a dashboard ends up disagreeing with itself.
//
// `trigger` names the asker -- "timer" for the interval, "admin" for the route -- and `result`
// what came of it: "ok", "failed", or "off" for a target that carries no material to read. The
// three results are kept apart because the reactions differ: a failing reload is a bad file an
// operator must fix, an "off" one is a request that had nothing to do and is worth knowing about
// only as a sign that something is calling the route on a plaintext plane.
inline void note_reload(metrics::Registry& registry, std::string_view trigger,
                        std::string_view result) {
    (void)registry.add_counter(
        "tinyrpc_tls_reload_total", "TLS material reloads, by who asked and what came of it",
        {{"trigger", std::string(trigger)}, {"result", std::string(result)}}, 1);
}

// Re-reads the material files on a timer.
//
// The thread is the reloader's own rather than a reactor timer on purpose: a client process has
// no reactor to hang a timer on, and a trust rotation that only works for servers would be a
// feature with an unexplained asymmetry. The cost is that whoever starts it stops it -- the
// destructor does that, and `stop()` is idempotent so an explicit one is safe too.
//
// Nothing here parses the configuration or knows a path: a tick is `Assembly::reload_from_files()`,
// which re-reads whatever the live settings name. A reloader therefore cannot introduce a key, a
// provider or a side that the startup did not already accept, and the interval is the only thing
// it decides.
//
// The observer runs on the reloader's thread and is allowed to block; it is the seam c3 and c4 use
// for the admin plane and the counters, and the seam a test uses instead of sleeping. Set it
// before `start()`, and treat it as immutable afterwards -- it is not synchronized, because the
// alternative is a lock on a path that exists to be cheap.
class Reloader {
public:
    using Observer = std::function<void(ReloadOutcome, std::string_view)>;

    // `interval` is how often to re-read. Zero or negative leaves the timer stopped: `start()`
    // refuses, so "reload every 0 seconds" cannot become a busy loop by accident.
    Reloader(Assembly assembly, std::chrono::milliseconds interval, Observer observer = {})
        : assembly_(std::move(assembly)), interval_(interval), observer_(std::move(observer)) {}

    Reloader(const Reloader&) = delete;
    Reloader& operator=(const Reloader&) = delete;
    Reloader(Reloader&&) = delete;
    Reloader& operator=(Reloader&&) = delete;

    ~Reloader() { stop(); }

    // Begins ticking. Refused with `INVALID_ARGUMENT` when already running or when the interval is
    // not positive: both are programming errors rather than deployment ones, and a silent no-op
    // would leave a process that believes it rotates.
    Expected<void> start() {
        if (interval_ <= std::chrono::milliseconds::zero()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (worker_.joinable()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        stopping_ = false;
        worker_ = std::thread([this] { run(); });
        return {};
    }

    // Ends ticking and waits for the thread. Idempotent, and safe to call from the destructor of an
    // object that was never started.
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!worker_.joinable()) {
                return;
            }
            stopping_ = true;
        }
        wake_.notify_all();
        worker_.join();
    }

    bool running() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return worker_.joinable();
    }

    std::chrono::milliseconds interval() const noexcept { return interval_; }

    // One re-read, on the calling thread. `start()` calls it on the timer; the admin plane calls it
    // on the connection's thread; a test calls it to avoid waiting at all.
    ReloadOutcome reload_now() {
        const Expected<void> result = assembly_.reload_from_files();
        attempts_.fetch_add(1, std::memory_order_relaxed);
        ReloadOutcome outcome = ReloadOutcome::Ok;
        std::string_view reason;
        if (!result) {
            // The `Assembly` has already logged which file refused and why; the code is carried to
            // the observer so the admin plane can answer with something more precise than "no".
            outcome = ReloadOutcome::Failed;
            reason = to_string(result.error());
            failures_.fetch_add(1, std::memory_order_relaxed);
        }
        if (observer_) {
            observer_(outcome, reason);
        }
        return outcome;
    }

    // Attempts and failures since construction, counting both timer ticks and explicit
    // `reload_now()` calls: an operator reading "0 failures" after a manual rotation expects the
    // manual one to be in the count.
    std::uint64_t attempts() const noexcept { return attempts_.load(std::memory_order_relaxed); }

    std::uint64_t failures() const noexcept { return failures_.load(std::memory_order_relaxed); }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stopping_) {
            if (wake_.wait_for(lock, interval_, [this] { return stopping_; })) {
                break;
            }
            lock.unlock();
            reload_now();
            lock.lock();
        }
    }

    Assembly assembly_;
    std::chrono::milliseconds interval_;
    Observer observer_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::thread worker_;
    std::atomic<std::uint64_t> attempts_{0};
    std::atomic<std::uint64_t> failures_{0};
};

}  // namespace tinyrpc::tls

#endif  // TINYRPC_NET_TLS_RELOADER_HPP
