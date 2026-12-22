#ifndef TINYRPC_HTTP_PROTOCOL_MUX_HPP
#define TINYRPC_HTTP_PROTOCOL_MUX_HPP

#include <atomic>
#include <cerrno>  // IWYU pragma: keep
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http {

// ALPN protocol identifiers, spelled the way the wire spells them. `http/1.1` is what a
// browser sends; `h2` is the only name HTTP/2 over TLS may be called, and a port that
// answers both advertises them in this order of preference.
inline constexpr std::string_view HTTP2_ALPN = "h2";
inline constexpr std::string_view HTTP1_ALPN = "http/1.1";

// One listener that answers HTTP/1 and HTTP/2 on the same socket.
//
// Two things can tell the versions apart, and which one is available depends on the
// transport:
//
//   * Behind TLS, ALPN. The handshake settles on `h2` or `http/1.1` before any application
//     byte exists, and the answer cannot be wrong, because the peer had to name it.
//   * Plain TCP (h2c, which is what a gRPC client on a private network uses), the first four
//     bytes. HTTP/2 begins its preface with `PRI `, which no HTTP method is, so four bytes
//     are enough to choose -- and fewer than four are enough when they already disagree with
//     the preface.
//
// A connection is decided once and then handed to the server that speaks its version, with
// the bytes the mux read along the way. Nothing above this point buffers a second time: the
// handover is the same transport, the same descriptor, and the same reactor.
//
// What this is not: a proxy. Both servers run in this process, on this reactor, and a
// connection that a TLS context rejected never reaches either of them.
class ProtocolMux {
public:
    struct Options {
        // Builds the byte stream for an accepted socket: empty means plain TCP, and a TLS
        // context plugs in here exactly as it does for either server. The context's ALPN list
        // is what decides the fast path, so a mux behind TLS wants `h2,http/1.1` configured.
        std::function<std::unique_ptr<Transport>(FdGuard)> transport_factory{};
        // How long a connection may stay undecided. A peer that connects and then says nothing
        // -- or a handshake that never finishes -- holds a descriptor otherwise, and the mux
        // has no request to time out on its behalf.
        std::uint32_t decision_timeout_ms = HTTP2_IDLE_TIMEOUT_SECONDS * 1000U;
        // The policy an undecided connection is counted against, held from accept to handover.
        // Empty means the mux counts nothing and leaves the version servers to police their own
        // sockets; one shared with them is the only way a peer cannot spend its share twice by
        // opening sockets that never say which version they speak.
        std::shared_ptr<governance::EdgePolicy> edge_policy{};
        // The `[tls]` section this listener serves with. The mux owns the socket, so this is
        // where TLS belongs when one port answers both versions -- and the arms must then
        // leave theirs off, which `start()` now refuses instead of ignoring.
        tls::Assembly tls{};
    };

    explicit ProtocolMux(Reactor& reactor) : ProtocolMux(reactor, Options{}) {}

    ProtocolMux(Reactor& reactor, Options options)
        : driver_holder_(reactor), driver_(driver_holder_.get()), options_(std::move(options)) {}

    explicit ProtocolMux(IoDriver& driver) : ProtocolMux(driver, Options{}) {}

    ProtocolMux(IoDriver& driver, Options options)
        : driver_holder_(driver), driver_(driver_holder_.get()), options_(std::move(options)) {}

    ~ProtocolMux() { stop(); }

    ProtocolMux(const ProtocolMux&) = delete;
    ProtocolMux& operator=(const ProtocolMux&) = delete;

    // Attaching a server is what makes its version answerable. Both may be attached, in
    // either order, and attaching after start() affects connections accepted from then on.
    void use_http1(HttpServer& server) noexcept { http1_ = &server; }

    void use_http2(http2::Http2Server& server) noexcept { http2_ = &server; }

    // Installs the policy a connection is counted against from accept to handover, and which
    // the handover passes on. The version servers normally hold the same object, so one peer's
    // sockets and calls all land in one table.
    void set_edge_policy(std::shared_ptr<governance::EdgePolicy> policy) noexcept {
        options_.edge_policy = std::move(policy);
    }

    std::shared_ptr<governance::EdgePolicy> edge_policy() const noexcept {
        return options_.edge_policy;
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (http1_ == nullptr && http2_ == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // One listener means one handshake and one certificate, so at most one of the three
        // surfaces may claim TLS. Two arms claiming it could only serve whichever answered
        // first, and an arm claiming it under a mux that already terminates TLS would encrypt
        // an already decrypted stream -- a peer could not read either, and both used to be
        // accepted in silence.
        const bool mux_tls = options_.tls.enabled();
        const bool http1_tls = http1_ != nullptr && http1_->options().tls.enabled();
        const bool http2_tls = http2_ != nullptr && http2_->options().tls.enabled();
        if ((mux_tls && (http1_tls || http2_tls)) || (http1_tls && http2_tls)) {
            TINYRPC_LOG_ERROR(
                "[tls] the mux and its version servers cannot each terminate TLS on one "
                "listener (mux=%s, HTTP/1=%s, HTTP/2=%s); configure it in one place",
                mux_tls ? "on" : "off", http1_tls ? "on" : "off", http2_tls ? "on" : "off");
            return ErrorCode::INVALID_ARGUMENT;
        }
        // Both servers need their timing machinery before they can be handed a connection:
        // the wheel that closes an idle HTTP/1 connection, the clock that sweeps idle HTTP/2
        // ones. Their own start() would have done this, but they do not own a listener here.
        if (http1_ != nullptr) {
            const Expected<void> prepared = http1_->prepare();
            if (!prepared) {
                return prepared.error();
            }
        }
        if (http2_ != nullptr) {
            const Expected<void> prepared = http2_->prepare();
            if (!prepared) {
                return prepared.error();
            }
        }
        // An `Upgrade: h2c` ends HTTP/1 at that request: the rest of the socket speaks HTTP/2,
        // and the bytes already read go with it. This is the only place the mux can learn both
        // halves -- the HTTP/1 server it handed out and the HTTP/2 one that takes the switch --
        // so the handover is installed here rather than left for a caller to wire twice.
        if (http1_ != nullptr && http2_ != nullptr) {
            http1_->set_upgrade_handler([this](HttpServer::Upgrade upgrade) {
                return http2_->adopt(upgrade.transport, upgrade.buffered);
            });
        }
        // Asked once, for the same reasons the version servers ask: a section beside a
        // hand-built factory, and a client-side assembly on a listener.
        custom_layer_ = options_.transport_factory
                            ? tls::Custom::from_factory(
                                  std::make_shared<const tls::Factory>(options_.transport_factory))
                            : tls::Custom{};
        const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
        if (!wired) {
            return wired.error();
        }
        auto listener = create_tcp_listener(ip, port);
        if (!listener.has_value()) {
            return listener.error();
        }
        const auto bound = bound_port(listener->get());
        if (!bound.has_value()) {
            return bound.error();
        }
        acceptor_ =
            std::make_unique<Acceptor>(std::move(*listener), [this] { return accept_pending(); });
        const auto added =
            driver_.add(acceptor_->fd(), acceptor_.get(), EventMask::READABLE | EventMask::EDGE);
        if (!added.has_value()) {
            acceptor_.reset();
            return added.error();
        }
        clock_ = std::make_unique<::tinyrpc::net::internal::PeriodicTimer>(
            driver_, TIMER_WHEEL_TICK_MS, [this] { on_tick(); });
        if (!clock_->valid()) {
            (void)driver_.remove(acceptor_->fd());
            acceptor_.reset();
            clock_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        port_ = bound.value();
        TINYRPC_LOG_INFO("http listener on %s:%u answers %s", std::string(ip).c_str(), port_,
                         describe_versions().c_str());
        return make_ok();
    }

    // Reactor thread only, or after the loop stopped: it unregisters descriptors. Connections
    // already handed over belong to their server and are not touched here.
    void stop() {
        if (acceptor_ != nullptr) {
            (void)driver_.remove(acceptor_->fd());
            acceptor_.reset();
        }
        if (clock_ != nullptr) {
            clock_.reset();
        }
        for (auto& entry : pending_) {
            (void)driver_.remove(entry.second->fd());
            entry.second->close();
        }
        pending_.clear();
        live_pending_.store(0, std::memory_order_relaxed);
        port_ = 0;
    }

    std::uint16_t port() const noexcept { return port_; }

    // Named like the counters on the two servers, and like `pending_count()` below: what is
    // reported is a count, not the connections themselves.
    std::uint64_t http1_connection_count() const noexcept {
        return http1_connection_count_.load(std::memory_order_relaxed);
    }

    std::uint64_t http2_connection_count() const noexcept {
        return http2_connection_count_.load(std::memory_order_relaxed);
    }

    std::uint64_t refused_connection_count() const noexcept {
        return refused_connection_count_.load(std::memory_order_relaxed);
    }

    std::size_t pending_count() const noexcept {
        return live_pending_.load(std::memory_order_relaxed);
    }

private:
    enum class Decision { Wait, Http1, Http2, Unsupported };

    // Four bytes: `PRI ` from the preface, which is enough to tell h2c from a request line.
    static constexpr std::size_t SNIFF_BYTES = 4;

    class Acceptor : public EventHandler {
    public:
        Acceptor(FdGuard fd, std::function<bool()> on_accept)
            : fd_(std::move(fd)), on_accept_(std::move(on_accept)) {}

        bool handle_read() override { return on_accept_(); }
        bool handle_write() override { return true; }
        void handle_error() override {}
        NativeSocket fd() const override { return fd_.get(); }

    private:
        FdGuard fd_;
        std::function<bool()> on_accept_;
    };

    static std::uint64_t steady_now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    // One accepted connection that has not been attributed to a version yet.
    class Pending : public EventHandler {
    public:
        Pending(ProtocolMux& mux, std::uint64_t id, std::unique_ptr<Transport> transport,
                std::uint64_t deadline_ms, governance::EdgeConnection edge)
            : mux_(mux),
              id_(id),
              transport_(std::move(transport)),
              edge_(std::move(edge)),
              deadline_ms_(deadline_ms) {}

        NativeSocket fd() const override {
            return transport_ != nullptr ? transport_->fd() : INVALID_NATIVE_SOCKET;
        }

        bool handle_read() override { return pump(); }
        bool handle_write() override { return pump(); }
        void handle_error() override { close(); }

        bool resolved() const noexcept { return resolved_; }

        bool closed() const noexcept { return closed_; }

        std::uint64_t deadline_ms() const noexcept { return deadline_ms_; }

        void close() noexcept {
            transport_.reset();
            // A socket that never reached a server gives its connection share back here, so a
            // peer that opens and abandons sockets cannot spend the share it never used.
            edge_.release();
            closed_ = true;
        }

    private:
        // Reads until the bytes say which version the peer speaks. The handshake of a record
        // layer runs inside these reads: until it finishes there is no plaintext, which reads
        // back as "nothing right now" and leaves this loop waiting for the next event.
        bool pump() {
            if (closed_ || transport_ == nullptr) {
                return false;
            }
            for (;;) {
                switch (classify()) {
                    case Decision::Http2:
                        return hand(Decision::Http2);
                    case Decision::Http1:
                        return hand(Decision::Http1);
                    case Decision::Unsupported:
                        mux_.refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
                        close();
                        return false;
                    case Decision::Wait:
                        break;
                }
                std::uint8_t chunk[512];
                const IoResult received =
                    mux_.driver_.read(*transport_, MutableBufferView(chunk, sizeof(chunk)));
                if (received.ok() && received.bytes > 0) {
                    buffer_.append(chunk, static_cast<std::size_t>(received.bytes));
                    continue;
                }
                if (received.peer_closed()) {
                    close();
                    return false;
                }
                if (received.interrupted()) {
                    continue;
                }
                if (received.would_block()) {
                    return true;
                }
                close();
                return false;
            }
        }

        Decision classify() const {
            const std::string_view protocol =
                transport_ != nullptr ? transport_->negotiated_protocol() : std::string_view{};
            if (protocol == HTTP2_ALPN) {
                return Decision::Http2;
            }
            if (protocol == HTTP1_ALPN) {
                return Decision::Http1;
            }
            if (!protocol.empty()) {
                // Something this port does not serve was negotiated. Guessing would answer a
                // protocol the peer did not ask for, so the connection ends here instead.
                TINYRPC_LOG_WARN("http mux: peer negotiated %.*s, which this port does not serve",
                                 static_cast<int>(protocol.size()), protocol.data());
                return Decision::Unsupported;
            }
            const BufferView head = buffer_.view();
            const std::string_view preface = ::tinyrpc::http2::internal::CLIENT_PREFACE;
            for (std::size_t index = 0; index < head.size() && index < SNIFF_BYTES; ++index) {
                if (head[index] != static_cast<std::uint8_t>(preface[index])) {
                    return Decision::Http1;
                }
            }
            if (head.size() >= SNIFF_BYTES) {
                return Decision::Http2;
            }
            return Decision::Wait;
        }

        // ALPN can decide before any application byte has been read, while the old
        // registration already holds a completed read with the first client bytes. Drain
        // that buffer before remove() discards the old SocketState; on a completion backend
        // the bytes were already taken from the kernel and would otherwise be lost.
        void drain_buffered() {
            for (;;) {
                std::uint8_t chunk[512];
                const IoResult received = mux_.driver_.read_buffered(
                    *transport_, MutableBufferView(chunk, sizeof(chunk)));
                if (received.ok() && received.bytes > 0) {
                    buffer_.append(chunk, static_cast<std::size_t>(received.bytes));
                    continue;
                }
                if (received.interrupted()) {
                    continue;
                }
                return;
            }
        }

        bool hand(Decision decision) {
            drain_buffered();
            resolved_ = true;
            TINYRPC_LOG_DEBUG("http mux connection id=%llu decided %s",
                              static_cast<unsigned long long>(id_),
                              decision == Decision::Http2 ? "HTTP/2" : "HTTP/1");
            // Off the reactor before the target server puts the same descriptor on it: one
            // descriptor has one handler, and the reactor refuses a second registration.
            (void)mux_.driver_.remove(fd());
            const std::string preloaded(buffer_.view().as_string_view());
            std::unique_ptr<Transport> transport = std::move(transport_);
            // The charge travels with the socket: the server releases it when the connection
            // ends, and a handover that is refused gives it back through the parameter's own
            // destructor. Releasing it here as well would let one socket return two shares.
            if (decision == Decision::Http2) {
                return mux_.hand_to_http2(std::move(transport), preloaded, std::move(edge_));
            }
            return mux_.hand_to_http1(std::move(transport), preloaded, std::move(edge_));
        }

        ProtocolMux& mux_;
        std::uint64_t id_;
        std::unique_ptr<Transport> transport_;
        governance::EdgeConnection edge_;
        Buffer buffer_;
        std::uint64_t deadline_ms_ = 0;
        bool resolved_ = false;
        bool closed_ = false;
    };

    bool hand_to_http1(std::unique_ptr<Transport> transport, std::string_view preloaded,
                       governance::EdgeConnection edge) {
        if (http1_ == nullptr) {
            refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Count before adopt(): a preloaded request can be answered and closed inside adopt(),
        // so a caller observing the response must already see the connection counted.
        http1_connection_count_.fetch_add(1, std::memory_order_relaxed);
        // A refused adopt() leaves `transport` with us, so the count is rolled back before the
        // socket closes: a peer that sees the refusal never finds the connection counted.
        if (!http1_->adopt(transport, preloaded, std::move(edge))) {
            http1_connection_count_.fetch_sub(1, std::memory_order_relaxed);
            refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool hand_to_http2(std::unique_ptr<Transport> transport, std::string_view preloaded,
                       governance::EdgeConnection edge) {
        if (http2_ == nullptr) {
            refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Same ordering as HTTP/1: adopt() may write SETTINGS or an early response before it
        // returns, so the counter has to be visible first.
        http2_connection_count_.fetch_add(1, std::memory_order_relaxed);
        // Same ordering as HTTP/1: roll back the count before the refused socket closes.
        if (!http2_->adopt(transport, preloaded, std::move(edge))) {
            http2_connection_count_.fetch_sub(1, std::memory_order_relaxed);
            refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool accept_pending() {
        for (;;) {
            FdGuard accepted;
            const IoResult result = driver_.accept(acceptor_->fd(), accepted);
            if (!result.ok() || !accepted.valid()) {
                if (result.would_block() || result.interrupted()) {
                    return true;
                }
                return true;
            }
            if (pending_.size() >= SERVER_MAX_CONNECTION_COUNT) {
                TINYRPC_LOG_WARN("http mux connection limit reached");
                continue;
            }
            // Before the transport, because a record layer's handshake is work: a peer over its
            // share is refused while the descriptor is still a bare accepted socket. `continue`
            // drops the FdGuard, which closes it.
            governance::EdgeConnection edge;
            if (options_.edge_policy != nullptr) {
                const std::string peer = tinyrpc::peer_text(accepted.get());
                edge = governance::admit_edge(options_.edge_policy, peer, steady_now_ms());
                if (!edge.valid()) {
                    TINYRPC_LOG_WARN("http mux connection from %s refused: edge policy quota",
                                     peer.empty() ? "unknown" : peer.c_str());
                    refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
            // Per connection: the handshake is what a reload is for, and a factory cached at
            // start() would keep terminating with the certificate the process booted with.
            const auto wired = resolve_tls(options_.tls, custom_layer_, tls::Endpoint::accept());
            if (!wired) {
                TINYRPC_LOG_ERROR("http mux connection refused: the [tls] wiring does not resolve");
                refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            std::unique_ptr<Transport> transport;
            if (wired.value() != nullptr) {
                transport = (*wired.value())(std::move(accepted));
            } else {
                transport = std::make_unique<PlainTransport>(std::move(accepted));
            }
            if (transport == nullptr) {
                refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const std::uint64_t id = next_id_++;
            auto connection = std::make_unique<Pending>(
                *this, id, std::move(transport),
                steady_now_ms() + static_cast<std::uint64_t>(options_.decision_timeout_ms),
                std::move(edge));
            Pending* raw = connection.get();
            const auto added = driver_.add(raw->fd(), raw, EventMask::READABLE | EventMask::EDGE);
            if (!added.has_value()) {
                TINYRPC_LOG_DEBUG("http mux reactor add failed fd=%d", raw->fd());
                continue;
            }
            pending_.emplace(id, std::move(connection));
            live_pending_.fetch_add(1, std::memory_order_relaxed);
            (void)raw->handle_read();
        }
    }

    // One tick does both jobs a pending connection can need: closing the undecided ones past
    // their deadline, and deleting the ones that were handed over. Deletion lives here and not
    // in pump() because a pending object decides inside its own event handler, and destroying
    // it there would free an object the reactor is still dispatching.
    void on_tick() {
        const std::uint64_t now = steady_now_ms();
        for (auto iterator = pending_.begin(); iterator != pending_.end();) {
            const bool expired =
                !iterator->second->resolved() && now >= iterator->second->deadline_ms();
            if (expired) {
                TINYRPC_LOG_INFO("http mux connection id=%llu undecided after %u ms",
                                 static_cast<unsigned long long>(iterator->first),
                                 options_.decision_timeout_ms);
                (void)driver_.remove(iterator->second->fd());
                iterator->second->close();
                refused_connection_count_.fetch_add(1, std::memory_order_relaxed);
            }
            if (expired || iterator->second->resolved() || iterator->second->closed()) {
                iterator = pending_.erase(iterator);
                live_pending_.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            ++iterator;
        }
    }

    std::string describe_versions() const {
        std::string text;
        if (http1_ != nullptr) {
            text += "HTTP/1";
        }
        if (http2_ != nullptr) {
            text += text.empty() ? "HTTP/2" : " and HTTP/2";
        }
        return text;
    }

    ::tinyrpc::net::internal::IoDriverHolder driver_holder_;
    IoDriver& driver_;
    std::unique_ptr<Acceptor> acceptor_;
    std::unique_ptr<::tinyrpc::net::internal::PeriodicTimer> clock_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Pending>> pending_;
    HttpServer* http1_ = nullptr;
    http2::Http2Server* http2_ = nullptr;
    std::uint16_t port_ = 0;
    std::uint64_t next_id_ = 1;
    Options options_;
    // Built once in start() from `options_.transport_factory`, so the accept path copies a
    // reference instead of allocating a `std::function` per handshake.
    tls::Custom custom_layer_;
    std::atomic<std::size_t> live_pending_{0};
    std::atomic<std::uint64_t> http1_connection_count_{0};
    std::atomic<std::uint64_t> http2_connection_count_{0};
    std::atomic<std::uint64_t> refused_connection_count_{0};
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_PROTOCOL_MUX_HPP