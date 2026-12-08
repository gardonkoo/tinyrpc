#ifndef TINYRPC_RPC_CONNECTION_POOL_HPP
#define TINYRPC_RPC_CONNECTION_POOL_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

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
        : host_(std::move(host)), port_(port), options_(normalize(options)) {}

    ConnectionPool(const ConnectionPool&) = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;

    // Acquires a channel for immediate use. `now_ms` is the pool's millisecond
    // clock, injected so idle expiry is testable.
    Expected<ConnectionLease> acquire(std::uint64_t now_ms) {
        std::unique_ptr<RpcChannel> channel;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!idle_.empty()) {
                IdleEntry entry = std::move(idle_.front());
                idle_.pop_front();
                if (now_ms > entry.idle_since_ms &&
                    now_ms - entry.idle_since_ms > options_.idle_timeout_ms) {
                    --live_;
                    TINYRPC_LOG_DEBUG("dropping idle connection to %s:%u", host_.c_str(), port_);
                    continue;
                }
                channel = std::move(entry.channel);
                break;
            }
            if (channel == nullptr) {
                if (live_ >= options_.max_connections) {
                    TINYRPC_LOG_WARN("connection pool for %s:%u is exhausted (%zu/%zu)",
                                     host_.c_str(), port_, live_, options_.max_connections);
                    return ErrorCode::RESOURCE_EXHAUSTED;
                }
                ++live_;
                ++created_;
            }
        }
        if (channel == nullptr) {
            channel = std::make_unique<RpcChannel>(host_, port_, options_.request_timeout_ms);
        }
        return ConnectionLease(this, std::move(channel));
    }

    Expected<ConnectionLease> acquire() { return acquire(now_ms()); }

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

    const std::string& host() const noexcept { return host_; }

    std::uint16_t port() const noexcept { return port_; }

    const ConnectionPoolOptions& options() const noexcept { return options_; }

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

    static ConnectionPoolOptions normalize(ConnectionPoolOptions options) {
        if (options.max_connections == 0) {
            options.max_connections = 1;
        }
        if (options.request_timeout_ms == 0) {
            options.request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
        }
        return options;
    }

    void release(std::unique_ptr<RpcChannel> channel, std::uint64_t now_ms) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (channel != nullptr && channel->connected()) {
                idle_.push_back(IdleEntry{std::move(channel), now_ms});
                return;
            }
            --live_;
            ++dropped_;
        }
    }

    std::string host_;
    std::uint16_t port_;
    ConnectionPoolOptions options_;

    mutable std::mutex mutex_;
    std::deque<IdleEntry> idle_;
    std::size_t live_ = 0;
    std::uint64_t created_ = 0;
    std::uint64_t dropped_ = 0;
};

inline void ConnectionLease::reset() noexcept {
    if (pool_ != nullptr && channel_ != nullptr) {
        pool_->release(std::move(channel_), ConnectionPool::now_ms());
    }
    pool_ = nullptr;
    channel_.reset();
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_CONNECTION_POOL_HPP
