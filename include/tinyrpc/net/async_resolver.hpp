#ifndef TINYRPC_NET_ASYNC_RESOLVER_HPP
#define TINYRPC_NET_ASYNC_RESOLVER_HPP

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/resolver.hpp"

namespace tinyrpc {

// One answer that came back after the call that asked for it had already returned.
struct ResolutionResult {
    ResolutionResult(std::string name, std::uint16_t service, Expected<EndpointSet> answer)
        : host(std::move(name)), port(service), endpoints(std::move(answer)) {}

    std::string host;
    std::uint16_t port = 0;
    // Value or error, exactly as the lookup answered. A name that does not exist and a
    // name server that timed out are different facts, and only the caller knows which of
    // them means "drop the node".
    Expected<EndpointSet> endpoints;
};

// getaddrinfo with the wait moved to a thread whose only job is to wait.
//
// A name lookup parks the calling thread for as long as the resolver takes -- seconds when
// a name server is unreachable, and the timeout is not something this library sets. A loop
// that owns more than one object must not make that call on itself: a registry poll thread
// that does stops delivering every other name's changes for the duration, which is why a
// lookup here is a request plus a later answer rather than a call that returns when the
// kernel does.
//
// So submit() either hands the request to a worker or refuses it, drain() returns the
// answers that finished, and neither blocks. The caller polls drain() at whatever rate it
// already runs at -- there is no callback, because a callback would run on the worker and
// quietly move the caller's work onto a thread it did not choose.
class AsyncResolver {
public:
    // How one name becomes addresses. Defaults to a lookup with no cache in front of it; a
    // caller that has a cache (Resolver) passes its own, so the queue is not asked for an
    // answer the caller already has.
    using LookupFn = std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)>;

    struct Config {
        // Threads that may sit inside getaddrinfo at once. More than one pays off only when
        // several names are looked up in the same cycle; each is a stack, and while a
        // lookup hangs it is a thread doing nothing else.
        std::size_t workers = DNS_RESOLVER_WORKERS;
        // Requests accepted but not yet drained. This is the bound that turns a hanging
        // resolver into a refused submit -- one cycle of no news, which the next cycle
        // repeats anyway -- instead of a queue that grows for as long as the outage lasts.
        std::size_t queue_capacity = DNS_RESOLVER_QUEUE_MAX;
    };

    // A resolver with the default lookup (one getaddrinfo per request, no cache in front of
    // it) and the default limits.
    explicit AsyncResolver(LookupFn lookup = nullptr) : lookup_(std::move(lookup)) {
        start_workers();
    }

    // With an explicit configuration. Two constructors rather than a `Config` default
    // argument, because a default argument is not a complete-class context: `Config{}` there
    // is evaluated before the nested type's default member initialisers are available.
    AsyncResolver(LookupFn lookup, Config config) : lookup_(std::move(lookup)), config_(config) {
        start_workers();
    }

    // Waits for the lookups already inside the kernel, not for the queue: a request no worker
    // has started is dropped. That wait has no deadline here, and this class cannot give it
    // one -- the default lookup is a single `getaddrinfo`, and `Resolver` keeps a cache TTL
    // and no per-call timeout, so how long a worker sits inside the resolver is the
    // platform's retry budget rather than a number the framework sets. A caller that has to
    // bound its own shutdown passes a `LookupFn` that has a deadline. The alternative, the
    // destructor walking away from a worker, means detaching a thread that is still holding a
    // pointer to this object.
    ~AsyncResolver() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
            queue_.clear();
        }
        wakeup_.notify_all();
        for (std::thread& worker : workers_) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    AsyncResolver(const AsyncResolver&) = delete;
    AsyncResolver& operator=(const AsyncResolver&) = delete;

    // Queues one lookup. False means the queue is full or the resolver is shutting down,
    // and the caller decides what that costs.
    bool submit(std::string host, std::uint16_t port) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_) {
                return false;
            }
            if (outstanding_ >= config_.queue_capacity) {
                TINYRPC_LOG_WARN("resolution queue is full at %zu request(s), dropping %s:%u",
                                 config_.queue_capacity, host.c_str(), port);
                return false;
            }
            queue_.emplace_back(std::move(host), port);
            ++outstanding_;
        }
        wakeup_.notify_one();
        return true;
    }

    // Every answer that finished since the last call. The caller keeps them.
    std::vector<ResolutionResult> drain() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<ResolutionResult> answers;
        answers.swap(done_);
        outstanding_ -= answers.size();
        return answers;
    }

    // Requests queued or inside getaddrinfo, including answers not yet drained.
    std::size_t outstanding() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return outstanding_;
    }

private:
    // Runs after the members are constructed and before any request can be submitted.
    void start_workers() {
        if (config_.workers == 0) {
            config_.workers = 1;
        }
        if (config_.queue_capacity == 0) {
            config_.queue_capacity = 1;
        }
        if (lookup_ == nullptr) {
            lookup_ = [](std::string_view host, std::uint16_t port) {
                return Resolver::resolve_once(host, port);
            };
        }
        workers_.reserve(config_.workers);
        for (std::size_t index = 0; index < config_.workers; ++index) {
            workers_.emplace_back([this] { work(); });
        }
    }

    void work() {
        for (;;) {
            std::pair<std::string, std::uint16_t> request;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wakeup_.wait(lock, [this] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) {
                    return;
                }
                request = std::move(queue_.front());
                queue_.pop_front();
            }
            Expected<EndpointSet> answer = lookup_(request.first, request.second);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                done_.emplace_back(std::move(request.first), request.second, std::move(answer));
            }
        }
    }

    LookupFn lookup_;
    Config config_;

    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::deque<std::pair<std::string, std::uint16_t>> queue_;
    std::vector<ResolutionResult> done_;
    std::size_t outstanding_ = 0;
    bool stop_ = false;
    std::vector<std::thread> workers_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_ASYNC_RESOLVER_HPP