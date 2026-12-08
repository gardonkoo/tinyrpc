#ifndef TINYRPC_HTTP_HTTP_SERVER_HPP
#define TINYRPC_HTTP_HTTP_SERVER_HPP

#include <sys/socket.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http {

// Minimal HTTP/1.x server for the admin interface: GET / POST only, no TLS, no
// chunked bodies, one request per connection (the response always carries
// Connection: close, which is valid HTTP/1.0 behavior). Requests are parsed
// incrementally and bounded by the HTTP_MAX_* limits, so an oversized or
// malformed request gets a 4xx and the connection is dropped.
class HttpServer {
public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;

    explicit HttpServer(EpollReactor& reactor) : reactor_(reactor) {}

    ~HttpServer() { stop(); }

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Exact path match; the query string is stripped before routing.
    void route(HttpMethod method, std::string path, Handler handler) {
        routes_[key(method, path)] = std::move(handler);
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) {
        auto listener = create_tcp_listener(ip, port);
        if (!listener.has_value()) {
            return listener.error();
        }
        const auto bound = bound_port(listener->get());
        if (!bound.has_value()) {
            return bound.error();
        }
        acceptor_ = std::make_unique<Acceptor>(reactor_, std::move(*listener),
                                               [this] { return accept_pending(); });
        const auto added =
            reactor_.add(acceptor_->fd(), acceptor_.get(), EpollReactor::READ_EVENTS | EPOLLET);
        if (!added.has_value()) {
            acceptor_.reset();
            return added.error();
        }
        port_ = bound.value();
        TINYRPC_LOG_INFO("http admin server listening on %s:%u", std::string(ip).c_str(), port_);
        return make_ok();
    }

    void stop() {
        if (acceptor_ != nullptr) {
            (void)reactor_.remove(acceptor_->fd());
            acceptor_.reset();
        }
        for (auto& entry : connections_) {
            entry.second->close();
        }
        connections_.clear();
        port_ = 0;
    }

    std::uint16_t port() const noexcept { return port_; }

    std::uint64_t request_count() const noexcept {
        return requests_.load(std::memory_order_relaxed);
    }

    std::uint64_t error_count() const noexcept { return errors_.load(std::memory_order_relaxed); }

private:
    friend class HttpConnection;

    class Acceptor : public EventHandler {
    public:
        Acceptor(EpollReactor& reactor, FdGuard fd, std::function<bool()> on_accept)
            : reactor_(reactor), fd_(std::move(fd)), on_accept_(std::move(on_accept)) {}

        bool handle_read() override { return on_accept_(); }
        bool handle_write() override { return true; }
        void handle_error() override {}
        int fd() const override { return fd_.get(); }

    private:
        EpollReactor& reactor_;
        FdGuard fd_;
        std::function<bool()> on_accept_;
    };

    class HttpConnection : public EventHandler {
    public:
        HttpConnection(HttpServer& server, FdGuard fd) : server_(server), fd_(std::move(fd)) {}

        int fd() const override { return fd_.get(); }

        void close() noexcept {
            fd_.reset();
            closed_ = true;
        }

        // Closes the socket as soon as the response is out, so the peer sees
        // EOF instead of waiting for the next sweep.
        void close_now() noexcept {
            fd_.reset();
            closed_ = true;
        }

        bool closed() const noexcept { return closed_; }

        bool handle_read() override {
            std::uint8_t chunk[4096];
            for (;;) {
                const ssize_t received = ::recv(fd_.get(), chunk, sizeof(chunk), 0);
                if (received > 0) {
                    incoming_.append(chunk, static_cast<std::size_t>(received));
                    continue;
                }
                if (received == 0) {
                    close_now();
                    return false;
                }
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                close_now();
                return false;
            }
            return consume_requests();
        }

        bool handle_write() override {
            if (!flush()) {
                close_now();
                return false;
            }
            if (out_offset_ >= outgoing_.size()) {
                close_now();
                return false;
            }
            return true;
        }

        void handle_error() override { close_now(); }

    private:
        bool consume_requests() {
            while (!closed_ && !incoming_.empty()) {
                const Expected<HttpRequest> parsed = parse_http_request(incoming_.view());
                if (!parsed.has_value()) {
                    if (parsed.error() == ErrorCode::TRUNCATED) {
                        return true;
                    }
                    server_.errors_.fetch_add(1, std::memory_order_relaxed);
                    respond_error(parsed.error());
                    close_now();
                    return false;
                }
                const HttpRequest& request = parsed.value();
                incoming_.consume(request.encoded_size);
                server_.requests_.fetch_add(1, std::memory_order_relaxed);
                const HttpResponse response = server_.dispatch(request);
                outgoing_ = response.serialize(false);
                out_offset_ = 0;
                if (!flush()) {
                    close_now();
                    return false;
                }
                if (out_offset_ < outgoing_.size()) {
                    reactor_modify_write();
                    return true;
                }
                // One request per connection: close after the response is out.
                close_now();
                return false;
            }
            return true;
        }

        void respond_error(ErrorCode error) {
            HttpResponse response;
            response.status = error == ErrorCode::HTTP_METHOD_NOT_ALLOWED ? 405
                              : error == ErrorCode::HTTP_BODY_TOO_LARGE   ? 413
                              : error == ErrorCode::HTTP_HEADER_TOO_LARGE ||
                                      error == ErrorCode::HTTP_TOO_MANY_HEADERS
                                  ? 431
                                  : 400;
            response.body = std::string(HttpResponse::reason_phrase(response.status));
            outgoing_ = response.serialize(false);
            out_offset_ = 0;
            if (!flush()) {
                close_now();
            }
        }

        bool flush() {
            while (out_offset_ < outgoing_.size()) {
                const ssize_t sent = ::send(fd_.get(), outgoing_.data() + out_offset_,
                                            outgoing_.size() - out_offset_, MSG_NOSIGNAL);
                if (sent > 0) {
                    out_offset_ += static_cast<std::size_t>(sent);
                    continue;
                }
                if (sent < 0 && errno == EINTR) {
                    continue;
                }
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return true;
                }
                return false;
            }
            return true;
        }

        void reactor_modify_write() {
            if (!server_.reactor_.modify(fd_.get(), EpollReactor::WRITE_EVENTS).has_value()) {
                closed_ = true;
            }
        }

        HttpServer& server_;
        FdGuard fd_;
        Buffer incoming_;
        std::string outgoing_;
        std::size_t out_offset_ = 0;
        bool closed_ = false;
    };

    static std::string key(HttpMethod method, std::string_view path) {
        std::string key = method == HttpMethod::GET ? "GET " : "POST ";
        key.append(path);
        return key;
    }

    HttpResponse dispatch(const HttpRequest& request) const {
        const auto iterator = routes_.find(key(request.method, request.path));
        if (iterator == routes_.end()) {
            HttpResponse response;
            response.status = 404;
            response.body = "Not Found";
            return response;
        }
        return iterator->second(request);
    }

    bool accept_pending() {
        for (;;) {
            auto accepted = accept_connection(acceptor_->fd());
            if (!accepted.has_value()) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    reap_closed();
                    return true;
                }
                if (errno == EINTR) {
                    continue;
                }
                return true;
            }
            if (connections_.size() >= SERVER_MAX_CONNECTION_COUNT) {
                TINYRPC_LOG_WARN("http server connection limit reached");
                continue;
            }
            const std::uint64_t id = next_id_++;
            auto connection = std::make_unique<HttpConnection>(*this, std::move(*accepted));
            const auto added = reactor_.add(connection->fd(), connection.get(),
                                            EpollReactor::READ_EVENTS | EPOLLET);
            if (!added.has_value()) {
                TINYRPC_LOG_DEBUG("http reactor add failed fd=%d", connection->fd());
                continue;
            }
            TINYRPC_LOG_DEBUG("http accepted fd=%d id=%llu", connection->fd(),
                              static_cast<unsigned long long>(id));
            connections_.emplace(id, std::move(connection));
        }
    }

    void reap_closed() {
        for (auto iterator = connections_.begin(); iterator != connections_.end();) {
            if (!iterator->second->closed()) {
                ++iterator;
                continue;
            }
            iterator = connections_.erase(iterator);
        }
    }

    EpollReactor& reactor_;
    std::unique_ptr<Acceptor> acceptor_;
    std::uint16_t port_ = 0;
    std::uint64_t next_id_ = 1;
    std::unordered_map<std::uint64_t, std::unique_ptr<HttpConnection>> connections_;
    std::unordered_map<std::string, Handler> routes_;
    std::atomic<std::uint64_t> requests_{0};
    std::atomic<std::uint64_t> errors_{0};
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_SERVER_HPP
