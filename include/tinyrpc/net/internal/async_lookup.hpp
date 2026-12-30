#ifndef TINYRPC_NET_INTERNAL_ASYNC_LOOKUP_HPP
#define TINYRPC_NET_INTERNAL_ASYNC_LOOKUP_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/resolver.hpp"

namespace tinyrpc::net::internal {

// Name lookups that never run on the loop's thread.
//
// `AsyncDial` starts where an address list already exists; a client handed a name needs
// the step before it. getaddrinfo() blocks by definition and cannot be made not to, so the
// lookup runs on a pool worker -- a thread whose one job is to wait -- and the answer is
// posted back to the loop the way any other completion is: no polling tick and no drain
// loop on the caller's side, and the caller's work never runs on a thread it did not
// choose. `AsyncResolver` is the other arrangement of the same two facts, for a registry
// poll thread that drains at its own rate; a reactor has no such rate, so here the wake is
// the completion.
//
// This is internal wiring, deliberately not a knob: nothing about it appears in a public
// option or configuration file. A caller of the client facades sees only a dial that no
// longer parks a thread.
//
// The contract, stated instead of implied:
//
//  * The caller's side is the driver's thread. start() and cancel() are loop-thread calls,
//    and the answer is delivered on that same thread through IoDriver::post(), posted by
//    the worker that produced it. The callback never runs inside the start() call.
//  * One getaddrinfo per (host, port) in flight: a second ask for a name already being
//    looked up joins that lookup and gets the same answer. The answer is one fact for
//    everyone waiting on it, and N connections to one host should not queue N lookups
//    behind DNS_RESOLVER_WORKERS.
//  * The pool is bounded -- DNS_RESOLVER_WORKERS threads and DNS_RESOLVER_QUEUE_MAX queued
//    lookups -- and start() answers RESOURCE_EXHAUSTED when it is full, the same refusal
//    AsyncResolver makes. Nothing waits for a slot.
//  * No clock here, for the reason AsyncDial gives: the owner's deadline logic calls
//    cancel(). Cancelling drops that waiter without calling it; the lookup itself runs to
//    the end because getaddrinfo cannot be interrupted, and its answer still lands in the
//    cache it was asked through. A flight whose waiters all cancelled still completes and
//    clears itself, so a later ask for the same name joins what is left of it rather than
//    starting a second lookup.
//  * Nothing keeps a pointer to this object across the thread hop: the waiters and the
//    in-flight table live in a shared state that the posted task holds, so an answer that
//    lands after the object is gone is dropped instead of written through. The destructor
//    still joins the workers (ThreadPool::stop), which means it can wait for a lookup in
//    progress -- the same trade AsyncResolver's destructor makes, and the reason it belongs
//    on the loop's thread before the driver goes away.
class AsyncLookup {
public:
    using RequestId = std::uint64_t;

    // How one name becomes addresses. Defaults to `Resolver::resolve`, the bounded cache in
    // front of getaddrinfo, so a lookup goes through the same cache a synchronous resolve
    // would; a case passes its own so no test has to reach a name server.
    using LookupFn = std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)>;

    using Callback = std::function<void(RequestId, Expected<EndpointSet>)>;

    // `answers` is the cache the default lookup resolves through and must outlive this
    // object. Workers are started here; a pool that cannot start reports it at the first
    // start() as THREAD_POOL_NOT_RUNNING rather than throwing from a constructor.
    AsyncLookup(IoDriver& driver, Resolver& answers, LookupFn lookup = nullptr)
        : driver_(&driver),
          lookup_(std::move(lookup)),
          pool_(pool_options()),
          state_(std::make_shared<State>()) {
        if (lookup_ == nullptr) {
            Resolver* cache = &answers;
            lookup_ = [cache](std::string_view host, std::uint16_t port) {
                return cache->resolve(host, port);
            };
        }
        (void)pool_.start();
    }

    ~AsyncLookup() {
        // First the state, so a worker that posts while the pool drains finds nothing to
        // deliver. The join is the pool's own destructor: members are destroyed in reverse
        // declaration order, so `pool_` (declared after `lookup_`) stops and joins its
        // workers while `lookup_` is still alive for the tasks that call it. That join is
        // the part that can take as long as a lookup does.
        state_->alive = false;
        state_->flights.clear();
        state_->waiting = 0;
    }

    AsyncLookup(const AsyncLookup&) = delete;
    AsyncLookup& operator=(const AsyncLookup&) = delete;

    // Asks for `host`:`port` to be resolved. INVALID_ARGUMENT without starting anything
    // when the name is not one this tree resolves, the port is 0, or no callback was given;
    // RESOURCE_EXHAUSTED when every worker is busy and the queue is full.
    Expected<RequestId> start(std::string host, std::uint16_t port, Callback on_done) {
        if (!on_done || !Resolver::is_name(host) || port == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::string key = key_of(host, port);
        const RequestId id = state_->next_id++;
        const auto found = state_->flights.find(key);
        if (found != state_->flights.end()) {
            found->second.push_back(Waiter{id, std::move(on_done)});
            ++state_->waiting;
            return id;
        }
        std::vector<Waiter> waiters;
        waiters.push_back(Waiter{id, std::move(on_done)});
        state_->flights.emplace(key, std::move(waiters));
        ++state_->waiting;
        // Captures `this` on purpose: the destructor drains the pool before any member is
        // gone, so a queued task never reads a half-destroyed object. The posted task does
        // not -- it holds the shared state and nothing else.
        const Expected<void> queued = pool_.submit([this, state = state_, key, host, port] {
            const Expected<EndpointSet> answer = lookup_(host, port);
            driver_->post([state, key, answer] { complete(state, key, answer); });
        });
        if (!queued.has_value()) {
            state_->flights.erase(key);
            --state_->waiting;
            return queued.error();
        }
        return id;
    }

    // Drops one waiter without calling its callback. True when the id was still waiting.
    bool cancel(RequestId id) {
        for (auto& flight : state_->flights) {
            std::vector<Waiter>& waiters = flight.second;
            for (auto waiter = waiters.begin(); waiter != waiters.end(); ++waiter) {
                if (waiter->id == id) {
                    waiters.erase(waiter);
                    --state_->waiting;
                    return true;
                }
            }
        }
        return false;
    }

    // Requests waiting for an answer, including ones sharing a lookup in flight.
    std::size_t pending() const noexcept { return state_->waiting; }

private:
    struct Waiter {
        RequestId id = 0;
        Callback on_done;
    };

    // Everything a worker's posted task touches. Shared with that task, so the object this
    // belongs to may be gone by the time the task runs.
    struct State {
        // Keyed by host:port. Presence in the table means a worker holds that lookup.
        std::unordered_map<std::string, std::vector<Waiter>> flights;
        RequestId next_id = 1;
        std::size_t waiting = 0;
        bool alive = true;
    };

    static ThreadPool::Options pool_options() {
        ThreadPool::Options options;
        options.min_workers = DNS_RESOLVER_WORKERS;
        options.max_workers = DNS_RESOLVER_WORKERS;
        options.queue_capacity = DNS_RESOLVER_QUEUE_MAX;
        return options;
    }

    static std::string key_of(std::string_view host, std::uint16_t port) {
        std::string key(host);
        key.push_back(':');
        key.append(std::to_string(port));
        return key;
    }

    // Runs on the loop's thread, once per finished flight. The flight leaves the table
    // before the first callback runs, so a callback that asks for the same name again
    // starts a fresh lookup instead of appending to the one being delivered.
    static void complete(const std::shared_ptr<State>& state, const std::string& key,
                         const Expected<EndpointSet>& answer) {
        const auto found = state->flights.find(key);
        if (found == state->flights.end()) {
            return;
        }
        std::vector<Waiter> waiters = std::move(found->second);
        state->flights.erase(found);
        if (!state->alive) {
            state->waiting -= waiters.size();
            return;
        }
        for (Waiter& waiter : waiters) {
            --state->waiting;
            Callback callback = std::move(waiter.on_done);
            if (callback) {
                callback(waiter.id, answer);
            }
        }
    }

    IoDriver* driver_ = nullptr;
    LookupFn lookup_;
    ThreadPool pool_;
    std::shared_ptr<State> state_;
};

}  // namespace tinyrpc::net::internal

#endif  // TINYRPC_NET_INTERNAL_ASYNC_LOOKUP_HPP