#ifndef TINYRPC_RPC_CONNECTION_POOL_HPP
#define TINYRPC_RPC_CONNECTION_POOL_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::rpc {

struct ConnectionPoolOptions {
    // Hard cap on sockets handed out or parked for one backend node.
    std::size_t max_connections = CLIENT_MAX_CONNECTION_PER_NODE;
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    std::uint32_t request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // A channel idle for longer than this is closed instead of reused.
    std::uint32_t idle_timeout_ms = CLIENT_CONNECTION_IDLE_TIMEOUT_MS;
};

// Process wide ceiling on pooled channels, shared by any number of pools.
//
// A per node cap only bounds one backend; a client that fans out to many nodes
// can still exhaust its file descriptor budget. Hand the same budget to every
// pool a client creates and the summed live channel count stays inside
// `max_connections`. Accounting is lock free and all or nothing, so a pool never
// holds a reservation it did not pay for.
class ConnectionBudget {
public:
    explicit ConnectionBudget(std::size_t max_connections = CLIENT_DEFAULT_CONNECTION_BUDGET)
        : max_(max_connections == 0 ? 1 : max_connections) {}

    ConnectionBudget(const ConnectionBudget&) = delete;
    ConnectionBudget& operator=(const ConnectionBudget&) = delete;

    std::size_t max_connections() const noexcept { return max_; }

    std::size_t live_count() const noexcept { return live_.load(std::memory_order_relaxed); }

    // Refusals since construction. This is the only place a refusal means the process wide
    // budget and not a per node cap, so the count is kept here rather than at each caller: a
    // pool that hit its own max_connections refuses without touching this number, and an
    // operator reading it is asking precisely "am I out of process, or out of one node".
    std::size_t refused_count() const noexcept { return refused_.load(std::memory_order_relaxed); }

    // Reserves `count` slots at once; either all of them are reserved or none.
    bool try_acquire(std::size_t count = 1) noexcept {
        if (count == 0) {
            return true;
        }
        std::size_t current = live_.load(std::memory_order_relaxed);
        while (current + count <= max_) {
            if (live_.compare_exchange_weak(current, current + count, std::memory_order_relaxed)) {
                return true;
            }
        }
        refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    void release(std::size_t count = 1) noexcept {
        live_.fetch_sub(count, std::memory_order_relaxed);
    }

private:
    std::size_t max_;
    std::atomic<std::size_t> live_{0};
    std::atomic<std::size_t> refused_{0};
};

// The budget every client in this process shares unless it says otherwise.
//
// A per node cap only bounds one backend. A client that fans out to several nodes, and a
// process that builds several clients, only meet that sum of caps at the file descriptor
// limit -- which is the failure this exists to prevent. Sharing one instance by default is
// what makes the number a property of the process rather than of each client.
//
// The object is deliberately never destroyed: a client may outlive main (a static of its
// own, a test fixture torn down after the runner returns), and a budget torn down first
// would be read after its lifetime. One allocation, process lifetime, no destruction order
// to get right.
inline std::shared_ptr<ConnectionBudget> shared_connection_budget() {
    static const std::shared_ptr<ConnectionBudget>& budget = *new std::shared_ptr<ConnectionBudget>(
        std::make_shared<ConnectionBudget>(CLIENT_DEFAULT_CONNECTION_BUDGET));
    return budget;
}

// One reading of the defaults for both pools: a zero cap would build a pool that can never
// lend, and a zero timeout would make every call wait forever.
inline ConnectionPoolOptions normalize_pool_options(ConnectionPoolOptions options) {
    if (options.max_connections == 0) {
        options.max_connections = 1;
    }
    if (options.request_timeout_ms == 0) {
        options.request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    }
    return options;
}

class ConnectionPool;

// RAII handle over one pooled channel. The channel returns to the pool when the
// lease dies, and is closed instead of parked when it is disconnected, so a
// broken peer never re-enters the idle queue.
class ConnectionLease {
public:
    ConnectionLease() = default;
    ConnectionLease(ConnectionLease&& other) noexcept
        : pool_(other.pool_), channel_(std::move(other.channel_)) {
        other.pool_ = nullptr;
    }
    ConnectionLease& operator=(ConnectionLease&& other) noexcept {
        if (this != &other) {
            reset();
            pool_ = other.pool_;
            channel_ = std::move(other.channel_);
            other.pool_ = nullptr;
        }
        return *this;
    }
    ConnectionLease(const ConnectionLease&) = delete;
    ConnectionLease& operator=(const ConnectionLease&) = delete;

    ~ConnectionLease() { reset(); }

    bool valid() const noexcept { return channel_ != nullptr; }

    RpcChannel* channel() noexcept { return channel_.get(); }

    const RpcChannel* channel() const noexcept { return channel_.get(); }

    // Calls through the leased channel. Kept because a lease is also what a test uses to
    // drive one connection directly; the client's unary paths go through SharedChannelPool.
    Expected<Buffer> call(std::string_view service, std::string_view method, BufferView request,
                          std::uint32_t timeout_ms = 0) {
        if (channel_ == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        return channel_->call(service, method, request, timeout_ms);
    }

private:
    friend class ConnectionPool;

    ConnectionLease(ConnectionPool* pool, std::unique_ptr<RpcChannel> channel)
        : pool_(pool), channel_(std::move(channel)) {}

    void reset() noexcept;

    ConnectionPool* pool_ = nullptr;
    std::unique_ptr<RpcChannel> channel_;
};

// Per backend node channel pool: channels are created on demand up to
// `max_connections`, parked when released, reused while they stay connected and
// inside the idle window, and dropped otherwise. Every method is safe to call
// from worker threads; the idle queue is guarded by a short mutex because the
// pool is multi-producer and multi-consumer, and channel creation happens
// outside the lock so a slow connect never serializes the pool.
class ConnectionPool {
public:
    using Clock = std::chrono::steady_clock;

    ConnectionPool(std::string host, std::uint16_t port,
                   ConnectionPoolOptions options = ConnectionPoolOptions{})
        : host_(std::move(host)), port_(port), options_(normalize_pool_options(options)) {}

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    // Channels still parked here are charged to the budget until the pool dies,
    // so the owner's accounting stays exact even without a single acquire().
    ~ConnectionPool() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (budget_ != nullptr && live_ != 0) {
            budget_->release(live_);
        }
    }

    // Acquires a channel for immediate use. `now_ms` is the pool's millisecond
    // clock, injected so idle expiry is testable.
    //
    // A parked socket is handed out only after it proves the peer is still there. Nothing on
    // this side closes it when the peer goes away, so a call written into a half-closed socket
    // succeeds locally and fails when the answer never comes: the caller spends a round trip to
    // learn what one peek would have said. The peek runs outside the lock, because it is a
    // syscall and the pool is shared, and the park is given up after the second dead socket in
    // a row -- one stale entry is bad luck, two mean the park is not worth walking.
    Expected<ConnectionLease> acquire(std::uint64_t now_ms) {
        std::unique_ptr<RpcChannel> parked;
        std::uint32_t dead = 0;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                parked = take_parked_locked(now_ms);
                if (parked == nullptr) {
                    const Expected<void> reserved = reserve_locked();
                    if (!reserved) {
                        return reserved.error();
                    }
                    break;
                }
            }
            if (!parked->peer_closed()) {
                return ConnectionLease(this, std::move(parked));
            }
            TINYRPC_LOG_DEBUG("dropping parked connection to %s:%u: the peer closed it",
                              host_.c_str(), port_);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                drop_locked();
                if (++dead < 2) {
                    continue;
                }
                const Expected<void> reserved = reserve_locked();
                if (!reserved) {
                    return reserved.error();
                }
            }
            break;
        }
        return ConnectionLease(
            this, std::make_unique<RpcChannel>(host_, port_, options_.request_timeout_ms));
    }

    Expected<ConnectionLease> acquire() { return acquire(now_ms()); }

    // Turns the pool into a draining one: no new lease is handed out, the parked
    // channels are closed, and a channel that comes back from a call is closed instead
    // of parked. The leases already out keep their channel, which is the whole point --
    // discovery removing a node must not fail the calls that are already on it.
    //
    // Releasing the pool itself is the caller's job, and it may do it as soon as
    // live_count() reaches zero.
    void begin_drain() {
        std::lock_guard<std::mutex> lock(mutex_);
        draining_ = true;
        while (!idle_.empty()) {
            idle_.pop_back();
            drop_locked();
        }
    }

    bool draining() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return draining_;
    }

    std::size_t live_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return live_;
    }

    std::size_t idle_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return idle_.size();
    }

    std::uint64_t created_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return created_;
    }

    std::uint64_t dropped_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    // Channels this pool was refused by the shared budget, as opposed to by its own cap. Kept
    // per pool because the budget cannot keep it: it sees a refusal, not who asked, and "which
    // node was turned away" is the question an operator holding a RESOURCE_EXHAUSTED has.
    std::uint64_t budget_refusals() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return budget_refusals_;
    }

    const std::string& host() const noexcept { return host_; }

    std::uint16_t port() const noexcept { return port_; }

    const ConnectionPoolOptions& options() const noexcept { return options_; }

    // Attaches a process wide ceiling, or detaches with a null pointer. Channels
    // this pool already holds are handed over to the new budget, and given back
    // when a different budget takes over, so the two never disagree. Returns
    // false when the new budget cannot cover them; nothing changes in that case.
    bool set_budget(std::shared_ptr<ConnectionBudget> budget) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (budget == budget_) {
            return true;
        }
        if (budget != nullptr && !budget->try_acquire(live_)) {
            TINYRPC_LOG_WARN("connection budget cannot cover %zu live channel(s) to %s:%u", live_,
                             host_.c_str(), port_);
            return false;
        }
        if (budget_ != nullptr) {
            budget_->release(live_);
        }
        budget_ = std::move(budget);
        return true;
    }

    static std::uint64_t now_ms() noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
                .count());
    }

private:
    friend class ConnectionLease;

    struct IdleEntry {
        std::unique_ptr<RpcChannel> channel;
        std::uint64_t idle_since_ms = 0;
    };

    // Takes the oldest parked channel that is still inside the idle window, or nothing. Expiry
    // retires a parked channel without counting it as a drop: dropped_count_ tracks channels
    // that died, not ones that aged out. The caller holds mutex_.
    std::unique_ptr<RpcChannel> take_parked_locked(std::uint64_t now_ms) {
        while (!idle_.empty()) {
            IdleEntry entry = std::move(idle_.front());
            idle_.pop_front();
            if (now_ms > entry.idle_since_ms &&
                now_ms - entry.idle_since_ms > options_.idle_timeout_ms) {
                --live_;
                if (budget_ != nullptr) {
                    budget_->release();
                }
                TINYRPC_LOG_DEBUG("dropping idle connection to %s:%u: parked for %llu ms",
                                  host_.c_str(), port_,
                                  static_cast<unsigned long long>(now_ms - entry.idle_since_ms));
                continue;
            }
            return std::move(entry.channel);
        }
        return nullptr;
    }

    // Claims one live slot for a channel about to be dialled, or says which cap refused it. The
    // caller holds mutex_.
    Expected<void> reserve_locked() {
        if (live_ >= options_.max_connections) {
            TINYRPC_LOG_WARN("connection pool for %s:%u is exhausted (%zu/%zu)", host_.c_str(),
                             port_, live_, options_.max_connections);
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        if (budget_ != nullptr && !budget_->try_acquire()) {
            ++budget_refusals_;
            TINYRPC_LOG_WARN("connection budget is full, no channel to %s:%u (%zu/%zu)",
                             host_.c_str(), port_, budget_->live_count(),
                             budget_->max_connections());
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        ++live_;
        ++created_;
        return Expected<void>{};
    }

    // Drops one live channel and returns its slot to the budget. The caller
    // holds mutex_.
    void drop_locked() noexcept {
        --live_;
        ++dropped_;
        if (budget_ != nullptr) {
            budget_->release();
        }
    }

    void release(std::unique_ptr<RpcChannel> channel, std::uint64_t now_ms) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (channel != nullptr && channel->connected() && !draining_) {
                idle_.push_back(IdleEntry{std::move(channel), now_ms});
                return;
            }
            drop_locked();
        }
    }

    std::string host_;
    std::uint16_t port_;
    ConnectionPoolOptions options_;

    mutable std::mutex mutex_;
    std::deque<IdleEntry> idle_;
    std::size_t live_ = 0;
    bool draining_ = false;
    std::uint64_t created_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t budget_refusals_ = 0;
    std::shared_ptr<ConnectionBudget> budget_;
};

inline void ConnectionLease::reset() noexcept {
    if (pool_ != nullptr && channel_ != nullptr) {
        pool_->release(std::move(channel_), ConnectionPool::now_ms());
    }
    pool_ = nullptr;
    channel_.reset();
}

// Channels shared by unary calls instead of leased to them, one per backend node.
//
// A unary call does not need a connection to itself: a channel already keys answers by
// request id, reads for every call in flight and bounds itself with
// CLIENT_MAX_INFLIGHT_PER_CONNECTION. A per-call lease therefore bought nothing but a socket
// per call in flight, and capped concurrency at the connection count. This pool hands the
// same channel to as many calls as it has room for and opens another only when every channel
// it holds is full.
//
// The structural difference from ConnectionPool is who owns the channel while a call is out.
// A lease takes the channel away, so the pool cannot lend it again until it comes back; here
// the pool keeps its own reference the whole time, which is what lets a second caller see the
// same channel. It also means a channel handed out here outlives a pool that is being torn
// down, so no deleter reaches back into the pool.
//
// What it costs is that a connection is shared luck: an error that closes the socket fails
// every call riding it, where a leased connection failed only its own. That is the ordinary
// multiplexed client model, and it is why the breaker still sees one failure per call rather
// than one per socket -- the calls, not the pool, report what happened.
class SharedChannelPool {
public:
    SharedChannelPool(std::string host, std::uint16_t port,
                      ConnectionPoolOptions options = ConnectionPoolOptions{})
        : host_(std::move(host)), port_(port), options_(normalize_pool_options(options)) {}

    SharedChannelPool(const SharedChannelPool&) = delete;
    SharedChannelPool& operator=(const SharedChannelPool&) = delete;

    ~SharedChannelPool() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (budget_ != nullptr && !channels_.empty()) {
            budget_->release(channels_.size());
        }
    }

    // What a caller holds while it rides a channel. One loan is one reserved slot: the pool
    // counts loans under its own lock, so two callers arriving together cannot both be told the
    // same free slot, and an entry with a loan on it is not the pool's to drop -- a channel
    // borrowed a moment ago is still dialling, and its borrower is the one that will hear about a
    // peer that is gone.
    //
    // The slot goes back on destruction, so a call that returns early still gives it back and
    // there is no release for a caller to forget.
    class Loan {
    public:
        Loan() noexcept = default;

        Loan(SharedChannelPool* pool, std::shared_ptr<RpcChannel> channel)
            : pool_(pool), channel_(std::move(channel)) {}

        Loan(Loan&& other) noexcept
            : pool_(std::exchange(other.pool_, nullptr)), channel_(std::move(other.channel_)) {}

        Loan& operator=(Loan&& other) noexcept {
            if (this != &other) {
                reset();
                pool_ = std::exchange(other.pool_, nullptr);
                channel_ = std::move(other.channel_);
            }
            return *this;
        }

        Loan(const Loan&) = delete;
        Loan& operator=(const Loan&) = delete;

        ~Loan() { reset(); }

        // Gives the slot back early: a call does that when its answer is in, rather than keeping
        // a slot it no longer uses for as long as the handle happens to live.
        void reset() noexcept {
            if (pool_ != nullptr) {
                pool_->give_back(channel_.get());
            }
            pool_ = nullptr;
            channel_.reset();
        }

        const std::shared_ptr<RpcChannel>& channel() const noexcept { return channel_; }

        RpcChannel* get() const noexcept { return channel_.get(); }

        RpcChannel* operator->() const noexcept { return channel_.get(); }

        explicit operator bool() const noexcept { return channel_ != nullptr; }

    private:
        SharedChannelPool* pool_ = nullptr;
        std::shared_ptr<RpcChannel> channel_;
    };

    // Lends a channel for one call, and reserves the slot that loan will use. The caller holds
    // the loan until its call is over; the channel stays here, so the next call starts from a
    // connection that is already warm.
    //
    // Reserving is not the same as counting what is already submitted. A slot is promised here,
    // under this pool's lock, and only consumed later inside the channel's send lock: a burst
    // that reads the submitted count therefore all sees the same idle channel and all comes back
    // with the same loan, which is a promise the channel then has to break. The loan is the
    // promise, so the count that decides is the count of loans.
    //
    // A channel nothing else is riding is proved alive before it is lent again, on the terms the
    // leased pool uses: a socket whose peer went away takes a write and then fails the call that
    // borrowed it. A channel another call is on is not probed -- that call is what will report
    // the peer -- which is also what keeps the peek off the hot path of a busy client.
    Expected<Loan> acquire(std::uint64_t now_ms) {
        for (;;) {
            std::shared_ptr<RpcChannel> channel;
            bool alone_on_it = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (draining_) {
                    return ErrorCode::CONNECTION_CLOSED;
                }
                retire_locked(now_ms);
                // The emptiest channel that still has a free slot, so a burst fills the sockets
                // already open before it pays for another one.
                Entry* chosen = nullptr;
                for (Entry& entry : channels_) {
                    if (entry.dead || entry.lent >= CLIENT_MAX_INFLIGHT_PER_CONNECTION) {
                        continue;
                    }
                    if (chosen == nullptr || entry.lent < chosen->lent) {
                        chosen = &entry;
                    }
                }
                if (chosen != nullptr) {
                    chosen->last_used_ms = now_ms;
                    alone_on_it = ++chosen->lent == 1;
                    channel = chosen->channel;
                } else {
                    // Both ceilings spent: every channel here is out of slots, and this node may
                    // not hold another socket. Nothing is refused for a channel that could have
                    // taken the call.
                    if (channels_.size() >= options_.max_connections) {
                        TINYRPC_LOG_WARN("shared pool for %s:%u is full (%zu/%zu)", host_.c_str(),
                                         port_, channels_.size(), options_.max_connections);
                        return ErrorCode::RESOURCE_EXHAUSTED;
                    }
                    if (budget_ != nullptr && !budget_->try_acquire()) {
                        ++budget_refusals_;
                        TINYRPC_LOG_WARN("connection budget is full, no channel to %s:%u (%zu/%zu)",
                                         host_.c_str(), port_, budget_->live_count(),
                                         budget_->max_connections());
                        return ErrorCode::RESOURCE_EXHAUSTED;
                    }
                    channel =
                        std::make_shared<RpcChannel>(host_, port_, options_.request_timeout_ms);
                    ++created_;
                    channels_.push_back(Entry{channel, now_ms, 1U, false});
                }
            }
            Loan loan(this, channel);
            // A channel created here has no socket yet, so there is nothing to ask about it.
            if (!alone_on_it || !channel->peer_closed()) {
                return loan;
            }
            TINYRPC_LOG_DEBUG("dropping shared connection to %s:%u: the peer closed it",
                              host_.c_str(), port_);
            // Marked, not dropped: this loan is still on the entry, and an entry is only ever
            // dropped by the pass that finds no loan on it. Giving the slot back here is what
            // lets that pass run on the next round.
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (Entry& entry : channels_) {
                    if (entry.channel == channel) {
                        entry.dead = true;
                        break;
                    }
                }
            }
            loan.reset();
        }
    }

    Expected<Loan> acquire() { return acquire(now_ms()); }

    // Turns off new loans and lets go of every channel no call is on. A call already out keeps
    // its channel -- the pool's own reference goes away, which is safe precisely because the
    // caller holds one too -- and the entry the last loan leaves behind is dropped by the next
    // retire pass, which is where a draining pool is swept to zero.
    void begin_drain() {
        std::lock_guard<std::mutex> lock(mutex_);
        draining_ = true;
        for (std::size_t index = 0; index < channels_.size();) {
            if (channels_[index].lent != 0) {
                ++index;
                continue;
            }
            drop_at(index);
        }
    }

    // Retires what cannot serve another call. Called when a draining pool is asked whether it
    // is done, because nothing else ticks for a pool that no longer lends.
    void sweep(std::uint64_t now_ms) {
        std::lock_guard<std::mutex> lock(mutex_);
        retire_locked(now_ms);
    }

    bool draining() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return draining_;
    }

    // Channels this pool holds, whether a call is on one or not. A draining pool reaches zero
    // once the last call it lent to is over.
    std::size_t live_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return channels_.size();
    }

    std::size_t busy_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t busy = 0;
        for (const Entry& entry : channels_) {
            if (entry.lent != 0) {
                ++busy;
            }
        }
        return busy;
    }

    std::uint64_t created_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return created_;
    }

    std::uint64_t dropped_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    // The same count as the leased pool keeps: refusals the shared budget made for this node,
    // kept apart from the ones this node's own max_connections made.
    std::uint64_t budget_refusals() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return budget_refusals_;
    }

    const std::string& host() const noexcept { return host_; }

    std::uint16_t port() const noexcept { return port_; }

    const ConnectionPoolOptions& options() const noexcept { return options_; }

    bool set_budget(std::shared_ptr<ConnectionBudget> budget) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (budget == budget_) {
            return true;
        }
        if (budget != nullptr && !budget->try_acquire(channels_.size())) {
            TINYRPC_LOG_WARN("connection budget cannot cover %zu shared channel(s) to %s:%u",
                             channels_.size(), host_.c_str(), port_);
            return false;
        }
        if (budget_ != nullptr) {
            budget_->release(channels_.size());
        }
        budget_ = std::move(budget);
        return true;
    }

    static std::uint64_t now_ms() noexcept { return ConnectionPool::now_ms(); }

private:
    struct Entry {
        std::shared_ptr<RpcChannel> channel;
        std::uint64_t last_used_ms = 0;
        // Slots promised to callers that are still holding this channel. It rises here under the
        // pool's lock and falls when a loan goes, so it is the one count the pool can decide on.
        std::size_t lent = 0;
        // The peer is known to be gone. The entry is kept until the last loan on it goes --
        // dropping it while somebody holds the channel would return the budget unit for a socket
        // that is still open -- and no caller is lent it again in the meantime.
        bool dead = false;
    };

    // Drops one channel and returns its slot to the budget. Only ever called on an entry with no
    // loan on it -- from a retire pass, a drain, or the sweep a draining pool is asked for -- so
    // the pool is that channel's only holder and the unit it releases is one no call is still
    // using. The caller holds mutex_.
    void drop_at(std::size_t index) noexcept {
        channels_[index].channel.reset();
        channels_.erase(channels_.begin() + static_cast<std::ptrdiff_t>(index));
        ++dropped_;
        if (budget_ != nullptr) {
            budget_->release();
        }
    }

    // A loan is over. The slot goes back and the entry's clock starts now, so the idle timeout
    // measures the time since the last call rather than the time since the last acquire. An entry
    // this loan was the last to hold is not dropped here: the next retire pass finds it with no
    // loan on it and decides, which keeps every drop in one place. The caller holds no lock.
    void give_back(RpcChannel* channel) noexcept {
        if (channel == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (Entry& entry : channels_) {
            if (entry.channel.get() != channel) {
                continue;
            }
            if (entry.lent != 0) {
                --entry.lent;
            }
            entry.last_used_ms = now_ms();
            return;
        }
    }

    // A channel with a loan on it is never retired, however old its last use looks: it is the
    // call that is old, not the channel that is idle, and an entry lent a moment ago is a channel
    // that has not even dialled yet. Its stamp is refreshed instead, so a long call does not look
    // idle the moment it ends. Everything the pool can prove nobody holds -- dead, never
    // connected, draining, or idle past the timeout -- leaves here, which is also the only place
    // a dying pool is reaped.
    void retire_locked(std::uint64_t now_ms) {
        for (std::size_t index = 0; index < channels_.size();) {
            Entry& entry = channels_[index];
            if (entry.lent != 0) {
                entry.last_used_ms = now_ms;
                ++index;
                continue;
            }
            if (entry.dead || !entry.channel->connected()) {
                drop_at(index);
                continue;
            }
            if (draining_ || (now_ms > entry.last_used_ms &&
                              now_ms - entry.last_used_ms > options_.idle_timeout_ms)) {
                drop_at(index);
                continue;
            }
            ++index;
        }
    }

    std::string host_;
    std::uint16_t port_;
    ConnectionPoolOptions options_;

    mutable std::mutex mutex_;
    std::vector<Entry> channels_;
    bool draining_ = false;
    std::uint64_t created_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t budget_refusals_ = 0;
    std::shared_ptr<ConnectionBudget> budget_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_CONNECTION_POOL_HPP
