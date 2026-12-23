#ifndef TINYRPC_NET_RESOLVER_HPP
#define TINYRPC_NET_RESOLVER_HPP

#include "tinyrpc/net/internal/io_backend.hpp"
#include "tinyrpc/net/internal/winsock.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <arpa/inet.h>
#endif

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace tinyrpc {

// One address a name resolved to, already in the numeric form a socket call takes.
struct Endpoint {
    std::string address;
    std::uint16_t port = 0;
};

using EndpointSet = std::vector<Endpoint>;

// Name resolution with a bounded cache. This is the only place in the framework that
// calls getaddrinfo, and it blocks by definition: the contract is that it runs on a
// caller's thread (RpcClient::add_node, a test), never on a reactor, a handler or an
// interceptor. A caller that cannot block does not call this at all -- it hands the lookup
// to AsyncResolver, which parks a thread that has nothing else to do -- and a thread that
// has declared the promise itself gets WOULD_BLOCK instead of a stalled event loop.
//
// The result is the whole set, not one address. A name that answers with three
// addresses names three replicas, and silently keeping the first is how a client ends
// up pinned to one of them.
//
// Cache semantics: a positive answer lives DNS_CACHE_TTL_MS, a negative one
// DNS_NEGATIVE_TTL_MS, both read from an injectable clock so the tests do not sleep.
// An expired entry is never used as a fallback -- a stale address is worse than a
// failed call that the caller can see.
class Resolver {
public:
    using Clock = std::chrono::steady_clock;

    Expected<EndpointSet> resolve(std::string_view host, std::uint16_t port) {
        return resolve(host, port, Clock::now());
    }

    Expected<EndpointSet> resolve(std::string_view host, std::uint16_t port,
                                  Clock::time_point now) {
        if (!is_name(host) || port == 0) {
            TINYRPC_LOG_WARN("refusing to resolve a malformed name of %zu byte(s), port %u",
                             host.size(), port);
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        const std::string key = make_key(host, port);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = cache_.find(key);
            if (found != cache_.end() && now < found->second.expires) {
                if (found->second.negative) {
                    return ErrorCode::NOT_FOUND;
                }
                return found->second.endpoints;
            }
        }
        Expected<EndpointSet> resolved = resolve_once(host, port);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            remember_locked(key, resolved, now);
        }
        return resolved;
    }

    // Drops every cached answer. Used when a caller has a reason to distrust the table,
    // and by the tests to prove a lookup actually reached the resolver.
    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        cache_.clear();
        order_.clear();
    }

    std::size_t cached_entry_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cache_.size();
    }

    // One lookup with no cache in front of it. Public because a caller that needs a
    // fresh answer should say so instead of clearing someone else's cache.
    static Expected<EndpointSet> resolve_once(std::string_view host, std::uint16_t port) {
        if (::tinyrpc::util::internal::blocking_forbidden()) {
            // getaddrinfo parks the thread for as long as the resolver takes, and this one
            // promised not to be parked. Refusing is the only answer it can act on: the
            // alternative is an event loop that stops dispatching until a name server
            // timeout expires.
            TINYRPC_LOG_WARN("refusing to resolve %s:%u on a thread that must not block",
                             std::string(host).c_str(), port);
            return ErrorCode::WOULD_BLOCK;
        }
        const Expected<void> winsock = ::tinyrpc::net::internal::ensure_winsock();
        if (!winsock) {
            return winsock.error();
        }
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        // The service is always a number we produced, so there is nothing to look up.
        hints.ai_flags = AI_NUMERICSERV;
        const std::string name(host);
        const std::string service = std::to_string(port);
        addrinfo* head = nullptr;
        const int status = ::getaddrinfo(name.c_str(), service.c_str(), &hints, &head);
        if (status != 0) {
            switch (status) {
                case EAI_NONAME:
                    return ErrorCode::NOT_FOUND;
                case EAI_MEMORY:
                    return ErrorCode::RESOURCE_EXHAUSTED;
                default:
#if defined(TINYRPC_IO_WINSOCK)
                    TINYRPC_LOG_WARN("resolver failed for %s:%u: %s", name.c_str(), port,
                                     ::gai_strerrorA(status));
#else
                    TINYRPC_LOG_WARN("resolver failed for %s:%u: %s", name.c_str(), port,
                                     ::gai_strerror(status));
#endif
                    return ErrorCode::IO_ERROR;
            }
        }
        EndpointSet endpoints;
        for (addrinfo* entry = head; entry != nullptr; entry = entry->ai_next) {
            // Bytes in, text out, through the seam: getaddrinfo answers in sockaddr form for
            // whichever families it found, and the endpoint this returns is a literal. Coming
            // through the seam means the family is decided once, in socket.hpp, instead of
            // here -- and an address of a family this tree does not carry is skipped by the
            // same rule that rejects one from a config file.
            const Expected<SocketAddress> resolved = socket_address_from_native(
                entry->ai_addr, static_cast<SocketLength>(entry->ai_addrlen));
            if (!resolved.has_value()) {
                continue;
            }
            const Expected<std::string> text = address_text(*resolved);
            if (!text.has_value()) {
                continue;
            }
            // The same address can come back twice (a name that is both a literal and an
            // answer), and two nodes for one endpoint would double its weight.
            bool duplicate = false;
            for (const Endpoint& known : endpoints) {
                if (known.address == text.value()) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) {
                continue;
            }
            if (endpoints.size() >= DNS_MAX_ENDPOINTS_PER_NAME) {
                TINYRPC_LOG_WARN("%s:%u resolves to more than %zu address(es), dropping the rest",
                                 name.c_str(), port, DNS_MAX_ENDPOINTS_PER_NAME);
                break;
            }
            endpoints.push_back(Endpoint{text.value(), port});
        }
        ::freeaddrinfo(head);
        if (endpoints.empty()) {
            return ErrorCode::NOT_FOUND;
        }
        return endpoints;
    }

    // What getaddrinfo is allowed to be asked about. A name is checked here rather than
    // there because a malformed one is a configuration mistake, and an error code that
    // says so is worth more than EAI_NONAME six frames down.
    static bool is_name(std::string_view host) noexcept {
        if (host.empty() || host.size() > DNS_MAX_HOST_NAME_LENGTH) {
            return false;
        }
        for (const char character : host) {
            const bool legal = (character >= 'a' && character <= 'z') ||
                               (character >= 'A' && character <= 'Z') ||
                               (character >= '0' && character <= '9') || character == '-' ||
                               character == '.' || character == '_' || character == ':';
            if (!legal) {
                return false;
            }
        }
        return true;
    }

private:
    struct CacheEntry {
        EndpointSet endpoints;
        Clock::time_point expires;
        bool negative = false;
    };

    static std::string make_key(std::string_view host, std::uint16_t port) {
        std::string key(host);
        key.push_back(':');
        key.append(std::to_string(port));
        return key;
    }

    // Stores one answer, evicting the oldest key when the ceiling is reached. The caller
    // holds mutex_.
    void remember_locked(const std::string& key, const Expected<EndpointSet>& resolved,
                         Clock::time_point now) {
        CacheEntry entry;
        if (resolved.has_value()) {
            entry.endpoints = resolved.value();
            entry.expires = now + std::chrono::milliseconds(DNS_CACHE_TTL_MS);
        } else if (resolved.error() == ErrorCode::NOT_FOUND) {
            // Only "this name has no address" is a fact worth remembering for a moment.
            // A resolver failure is not: caching it would turn a blip into five seconds
            // of guaranteed failure.
            entry.negative = true;
            entry.expires = now + std::chrono::milliseconds(DNS_NEGATIVE_TTL_MS);
        } else {
            return;
        }
        if (cache_.size() >= DNS_CACHE_MAX_ENTRIES && !cache_.count(key)) {
            while (!order_.empty() && cache_.size() >= DNS_CACHE_MAX_ENTRIES) {
                const std::string oldest = std::move(order_.front());
                order_.pop_front();
                cache_.erase(oldest);
            }
        }
        if (!cache_.count(key)) {
            order_.push_back(key);
        }
        cache_[key] = std::move(entry);
    }

    mutable std::mutex mutex_;
    std::unordered_map<std::string, CacheEntry> cache_;
    // Insertion order of the keys, so eviction is the oldest entry rather than an
    // arbitrary one.
    std::deque<std::string> order_;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_RESOLVER_HPP
