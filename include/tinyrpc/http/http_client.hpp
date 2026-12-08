#ifndef TINYRPC_HTTP_HTTP_CLIENT_HPP
#define TINYRPC_HTTP_HTTP_CLIENT_HPP

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http {

// Tunable timeouts for one synchronous request. Connect, write and read budgets
// are kept separate so a slow dial can be told apart from a slow response.
struct HttpClientOptions {
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    std::uint32_t write_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    std::uint32_t read_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
};

// One parsed HTTP response handed back to the caller.
struct HttpResponseMessage {
    int status = 0;
    std::string reason_phrase;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    const std::string* header(std::string_view name) const {
        for (const auto& entry : headers) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                return &entry.second;
            }
        }
        return nullptr;
    }
};

namespace detail {

// Maps a connect-time errno onto the closest framework error. Keeps refused,
// timed out and unreachable/invalid peers distinguishable instead of collapsing
// everything into SOCKET_ERROR.
inline ErrorCode classify_connect_errno(int err) noexcept {
    switch (err) {
        case ECONNREFUSED:
            return ErrorCode::HTTP_CONNECTION_REFUSED;
        case ETIMEDOUT:
            return ErrorCode::CONNECTION_TIMEOUT;
        case EHOSTUNREACH:
        case ENETUNREACH:
        case EADDRNOTAVAIL:
        case EHOSTDOWN:
        case ENETDOWN:
        case EACCES:
        case EPERM:
            return ErrorCode::ADDRESS_INVALID;
        default:
            return ErrorCode::SOCKET_ERROR;
    }
}

}  // namespace detail

// Minimal synchronous blocking HTTP/1.x client.
//
// One request owns one connection: the socket is dialed, the request is
// written, the response is read to completion, then the descriptor is closed.
// There is no keep-alive reuse, no TLS and no DNS resolution; the host must be
// an IPv4 literal. All failures travel through `Expected<T, ErrorCode>`, the
// client never throws.
//
// Supported request shapes: GET and POST with a body (Content-Length written
// automatically), caller supplied headers that may override the default
// Host / User-Agent / Connection entries. Supported response shapes: status
// line + headers + a Content-Length framed body. Chunked transfer encoding and
// HTTP/1.1 upgrades (101 Switching Protocols) are rejected with
// HTTP_PROTOCOL_UNSUPPORTED instead of being silently truncated.
class HttpClient {
public:
    using Clock = std::chrono::steady_clock;

    HttpClient(std::string host, std::uint16_t port, HttpClientOptions options = {})
        : host_(std::move(host)), port_(port), options_(options) {}

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    ~HttpClient() { close(); }

    // Adds or replaces a request header (case-insensitive match). A custom Host,
    // User-Agent or Connection entry overrides the matching default.
    void set_header(std::string_view name, std::string_view value) {
        for (auto& entry : custom_headers_) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                entry.second.assign(value);
                return;
            }
        }
        custom_headers_.emplace_back(std::string(name), std::string(value));
    }

    Expected<HttpResponseMessage> get(std::string_view target) {
        return request(HttpMethod::GET, target, {}, {});
    }

    Expected<HttpResponseMessage> post(std::string_view target, std::string_view body,
                                       std::string_view content_type = "application/octet-stream") {
        return request(HttpMethod::POST, target, body, content_type);
    }

    // Generic request entry point. `body` is ignored for GET; `content_type`
    // only applies when a non-empty body is sent.
    Expected<HttpResponseMessage> request(HttpMethod method, std::string_view target,
                                          std::string_view body = {},
                                          std::string_view content_type = {}) {
        if (target.empty() || target[0] != '/') {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (method != HttpMethod::GET && method != HttpMethod::POST) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        auto connected = connect_socket();
        if (!connected.has_value()) {
            return connected.error();
        }
        socket_ = std::move(connected.value());

        const std::string wire = build_request(method, target, body, content_type);
        const Clock::time_point write_deadline =
            Clock::now() + std::chrono::milliseconds(options_.write_timeout_ms);
        const Expected<void> sent = send_all(BufferView(wire), write_deadline);
        if (!sent.has_value()) {
            close();
            return sent.error();
        }

        Expected<HttpResponseMessage> response = receive_response();
        close();
        return response;
    }

    void close() noexcept {
        socket_.reset();
        incoming_.clear();
    }

private:
    bool has_custom_header(std::string_view name) const noexcept {
        for (const auto& entry : custom_headers_) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                return true;
            }
        }
        return false;
    }

    Expected<FdGuard> connect_socket() const {
        const auto address = make_ipv4_address(host_, port_);
        if (!address.has_value()) {
            return ErrorCode::ADDRESS_INVALID;
        }

        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return ErrorCode::SOCKET_ERROR;
        }
        FdGuard guard(fd);

        if (::connect(fd, reinterpret_cast<const sockaddr*>(&*address), sizeof(*address)) == 0) {
            return guard;
        }
        if (errno != EINPROGRESS) {
            return detail::classify_connect_errno(errno);
        }

        pollfd pending{};
        pending.fd = fd;
        pending.events = POLLOUT;
        int ready = 0;
        do {
            ready = ::poll(&pending, 1, static_cast<int>(options_.connect_timeout_ms));
        } while (ready < 0 && errno == EINTR);
        if (ready == 0) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (ready < 0) {
            return ErrorCode::IO_ERROR;
        }

        int error = 0;
        socklen_t length = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0) {
            return ErrorCode::SOCKET_ERROR;
        }
        if (error != 0) {
            return detail::classify_connect_errno(error);
        }

        int nodelay = 1;
        (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        return guard;
    }

    bool wait_ready(short events, const Clock::time_point& deadline) {
        for (;;) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (remaining <= 0) {
                return false;
            }
            pollfd pending{};
            pending.fd = socket_.get();
            pending.events = events;
            const int timeout = remaining > 1000 ? 1000 : static_cast<int>(remaining);
            const int ready = ::poll(&pending, 1, timeout);
            if (ready > 0) {
                return true;
            }
            if (ready == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
    }

    Expected<void> send_all(BufferView data, const Clock::time_point& deadline) {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t sent =
                ::send(socket_.get(), data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait_ready(POLLOUT, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            return ErrorCode::IO_ERROR;
        }
        return make_ok();
    }

    Expected<void> recv_into(Buffer& incoming, bool& peer_closed,
                             const Clock::time_point& deadline) {
        peer_closed = false;
        std::uint8_t chunk[4096];
        for (;;) {
            const ssize_t received = ::recv(socket_.get(), chunk, sizeof(chunk), 0);
            if (received > 0) {
                incoming.append(chunk, static_cast<std::size_t>(received));
                return make_ok();
            }
            if (received == 0) {
                peer_closed = true;
                return make_ok();
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait_ready(POLLIN, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            if (errno == ECONNRESET) {
                peer_closed = true;
                return make_ok();
            }
            return ErrorCode::IO_ERROR;
        }
    }

    std::string build_request(HttpMethod method, std::string_view target, std::string_view body,
                              std::string_view content_type) const {
        std::string output;
        output.reserve(128 + body.size());
        output += method == HttpMethod::GET ? "GET " : "POST ";
        output += target;
        output += " HTTP/1.1\r\n";

        output += "Host: ";
        output += host_;
        output += ':';
        output += std::to_string(port_);
        output += "\r\n";
        if (!has_custom_header("user-agent")) {
            output += "User-Agent: tinyrpc-http-client/1.0\r\n";
        }
        if (!has_custom_header("connection")) {
            output += "Connection: close\r\n";
        }
        for (const auto& entry : custom_headers_) {
            output += entry.first;
            output += ": ";
            output += entry.second;
            output += "\r\n";
        }
        if (!body.empty()) {
            output += "Content-Type: ";
            output += content_type.empty() ? "application/octet-stream" : content_type;
            output += "\r\nContent-Length: ";
            output += std::to_string(body.size());
            output += "\r\n";
        }
        output += "\r\n";
        output += body;
        return output;
    }

    Expected<HttpResponseMessage> receive_response() {
        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.read_timeout_ms);

        for (;;) {
            if (incoming_.as_string_view().find("\r\n\r\n") != std::string_view::npos) {
                break;
            }
            if (incoming_.size() > HTTP_MAX_HEADER_SIZE) {
                return ErrorCode::HTTP_HEADER_TOO_LARGE;
            }
            bool peer_closed = false;
            const Expected<void> got = recv_into(incoming_, peer_closed, deadline);
            if (!got.has_value()) {
                return got.error();
            }
            if (peer_closed) {
                return ErrorCode::HTTP_PARTIAL_RESPONSE;
            }
        }

        const std::string_view text = incoming_.as_string_view();
        const std::size_t header_end = text.find("\r\n\r\n");
        const std::string_view head = text.substr(0, header_end);

        const std::size_t line_end = head.find("\r\n");
        const std::string_view status_line = head.substr(0, line_end);
        const std::size_t first_space = status_line.find(' ');
        if (first_space == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        const std::size_t second_space = status_line.find(' ', first_space + 1);
        if (second_space == std::string_view::npos) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }

        const std::string_view version = status_line.substr(0, first_space);
        if (version.size() != 8 || version.substr(0, 5) != "HTTP/" || version[6] != '.' ||
            version[5] != '1' || (version[7] != '0' && version[7] != '1')) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }

        const std::string_view status_text =
            status_line.substr(first_space + 1, second_space - first_space - 1);
        if (status_text.size() != 3) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        int status = 0;
        for (const char character : status_text) {
            if (character < '0' || character > '9') {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            status = status * 10 + (character - '0');
        }
        const std::string_view reason = trim(status_line.substr(second_space + 1));

        HttpResponseMessage response;
        response.status = status;
        response.reason_phrase.assign(reason);

        std::size_t content_length = 0;
        bool has_content_length = false;
        bool chunked = false;

        std::size_t offset = line_end == std::string_view::npos ? head.size() : line_end + 2;
        while (offset < head.size()) {
            const std::size_t next = head.find("\r\n", offset);
            const std::string_view line = head.substr(
                offset, next == std::string_view::npos ? head.size() - offset : next - offset);
            offset = next == std::string_view::npos ? head.size() : next + 2;
            if (line.empty()) {
                continue;
            }
            if (response.headers.size() >= HTTP_MAX_HEADER_COUNT) {
                return ErrorCode::HTTP_TOO_MANY_HEADERS;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            const std::string_view name = trim(line.substr(0, colon));
            const std::string_view value = trim(line.substr(colon + 1));
            if (name.empty()) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            if (HttpRequest::equals_ignore_case(name, "transfer-encoding")) {
                // Split the comma separated list on tokens; chunked is the only
                // transfer encoding this client refuses outright.
                std::size_t cursor = 0;
                while (cursor < value.size()) {
                    const std::size_t comma = value.find(',', cursor);
                    const std::string_view token = trim(
                        value.substr(cursor, comma == std::string_view::npos ? value.size() - cursor
                                                                             : comma - cursor));
                    if (HttpRequest::equals_ignore_case(token, "chunked")) {
                        chunked = true;
                    }
                    if (comma == std::string_view::npos) {
                        break;
                    }
                    cursor = comma + 1;
                }
            } else if (HttpRequest::equals_ignore_case(name, "content-length")) {
                if (has_content_length || value.empty()) {
                    return ErrorCode::HTTP_MALFORMED_RESPONSE;
                }
                std::size_t parsed = 0;
                for (const char character : value) {
                    if (character < '0' || character > '9') {
                        return ErrorCode::HTTP_MALFORMED_RESPONSE;
                    }
                    parsed = parsed * 10 + static_cast<std::size_t>(character - '0');
                    if (parsed > HTTP_MAX_RESPONSE_SIZE) {
                        return ErrorCode::HTTP_BODY_TOO_LARGE;
                    }
                }
                content_length = parsed;
                has_content_length = true;
            }
            response.headers.emplace_back(std::string(name), std::string(value));
        }

        // A 101 answer upgrades the connection to another protocol; the client
        // has no handshake to continue with, so refuse it explicitly.
        if (status == 101) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }
        if (chunked) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }

        const std::size_t body_start = header_end + 4;
        while (incoming_.size() - body_start < content_length) {
            bool peer_closed = false;
            const Expected<void> got = recv_into(incoming_, peer_closed, deadline);
            if (!got.has_value()) {
                return got.error();
            }
            if (peer_closed) {
                return ErrorCode::HTTP_PARTIAL_RESPONSE;
            }
        }
        response.body = incoming_.as_string_view().substr(body_start, content_length);
        return response;
    }

    std::string host_;
    std::uint16_t port_ = 0;
    HttpClientOptions options_;
    std::vector<std::pair<std::string, std::string>> custom_headers_;
    FdGuard socket_;
    Buffer incoming_;
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_CLIENT_HPP
