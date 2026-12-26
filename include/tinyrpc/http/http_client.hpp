#ifndef TINYRPC_HTTP_HTTP_CLIENT_HPP
#define TINYRPC_HTTP_HTTP_CLIENT_HPP

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/internal/content_coding.hpp"
#include "tinyrpc/net/internal/transport_status.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http {

// What this client tells a peer about content codings, and what it undoes on the way back.
// One list, deliberately: a coding is advertised because a decoder for it is right here, so
// the two halves cannot drift into "asked for something it cannot read".
struct ContentDecoding {
    // Each entry is a coding this client accepts and can decode, in the order it prefers them.
    // Empty -- the default -- advertises nothing and decodes nothing, which is byte for byte
    // what this client did before the field existed.
    std::vector<std::pair<std::string, std::shared_ptr<const codec::Compressor>>> decoders{};
    // Ceiling on what one body may become while a coding is being undone. It is the same bound
    // a plain body has to fit -- and it has to be enforced here too, or a peer could slip past
    // the plain limit by hiding the bytes inside a coding.
    std::size_t max_decoded_body_size = HTTP_MAX_BODY_SIZE;
};

// Tunable timeouts for one synchronous request. Connect, write and read budgets
// are kept separate so a slow dial can be told apart from a slow response.
struct HttpClientOptions {
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    std::uint32_t write_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    std::uint32_t read_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // Ask for connection reuse when the peer agrees. A response that says `Connection:
    // close`, or one whose body length cannot be known in advance, closes the socket and
    // the next request dials again; nothing is ever reused when it is unsafe to.
    bool keep_alive_enabled = true;
    // Bounds applied to a response: the head and the header count are checked here, and
    // the body limit is what a caller sizes for its own traffic.
    HttpLimits limits{};
    // Follow a 3xx that names a destination. A caller that wants to see the redirect
    // itself turns this off and gets the response as it arrived.
    bool follow_redirects = true;
    // How many hops a redirect chain may take before it is reported as non-terminating.
    std::size_t max_redirects = HTTP_MAX_REDIRECTS;
    // Upload the body chunked instead of announcing its length. The bytes on the wire are the
    // same either way; the difference is that a chunked upload does not have to know how large
    // the body will be, which is what a caller streaming a body it has not finished needs.
    bool chunked_upload = false;
    // What this client advertises about codings, and what it undoes. See `ContentDecoding`.
    ContentDecoding content_coding{};
};

// One parsed HTTP response handed back to the caller.
struct HttpResponseMessage {
    int status = 0;
    std::string reason_phrase;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // The trailer section of a chunked body, in the order the peer sent it. Empty for any
    // other framing: there is nowhere to put a field after a body that had no terminator.
    std::vector<std::pair<std::string, std::string>> trailers;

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
// everything into SOCKET_IO_ERROR.
inline ErrorCode classify_connect_errno(int err) noexcept {
#if defined(TINYRPC_IO_WINSOCK)
    switch (err) {
        case WSAECONNREFUSED:
            return ErrorCode::HTTP_CONNECTION_REFUSED;
        case WSAETIMEDOUT:
            return ErrorCode::CONNECTION_TIMEOUT;
        case WSAEHOSTUNREACH:
        case WSAENETUNREACH:
        case WSAEADDRNOTAVAIL:
        case WSAEHOSTDOWN:
        case WSAENETDOWN:
        case WSAEACCES:
            return ErrorCode::ADDRESS_INVALID;
        default:
            return ErrorCode::SOCKET_IO_ERROR;
    }
#else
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
            return ErrorCode::SOCKET_IO_ERROR;
    }
#endif
}

}  // namespace detail

// Synchronous HTTP/1.x client.
//
// One request owns one connection by default: the socket is dialed, the request is
// written, the response is read to completion, then the descriptor is closed -- unless
// the peer and the framing both allow reuse, in which case the next request on this
// object skips the dial. A host may be a name (resolved through the bounded cache, IPv4
// answers only, each tried in order) or an IPv4 literal. A TLS context, when given,
// drives the record layer underneath; the parser above never sees a difference. All
// failures travel through `Expected<T, ErrorCode>`, the client never throws.
//
// Supported request shapes: any method token with an optional Content-Length
// body; `get`, `post` and the other standard methods are conveniences over the
// same path. Caller supplied
// headers may override the default Host / User-Agent / Connection entries.
// Supported response shapes: status line + headers + a Content-Length or
// chunked framed body. HTTP/1.1 upgrades (101 Switching Protocols) are rejected
// with HTTP_PROTOCOL_UNSUPPORTED instead of being silently truncated.
class HttpClient {
public:
    using Clock = std::chrono::steady_clock;

    HttpClient(std::string host, std::uint16_t port, HttpClientOptions options = {},
               std::shared_ptr<tls::Context> context = nullptr)
        : host_(std::move(host)),
          port_(port),
          options_(std::move(options)),
          tls_context_(std::move(context)) {}

    // Installs the assembly this client dials with. Takes effect on the next request, and an
    // open connection is dropped, since a stream built for another configuration cannot be
    // reused.
    void set_tls(tinyrpc::tls::Assembly assembly) {
        close();
        tls_ = std::move(assembly);
    }

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    ~HttpClient() { close(); }

    // Adds or replaces a request header (case-insensitive match). A custom Host,
    // User-Agent or Connection entry overrides the matching default.
    void set_header(std::string_view name, std::string_view value) {
        for (auto& [fst, snd] : custom_headers_) {
            if (HttpRequest::equals_ignore_case(fst, name)) {
                snd.assign(value);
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

    Expected<HttpResponseMessage> head(std::string_view target) {
        return request(HttpMethod::HEAD, target, {}, {});
    }

    Expected<HttpResponseMessage> put(std::string_view target, std::string_view body,
                                      std::string_view content_type = "application/octet-stream") {
        return request(HttpMethod::PUT, target, body, content_type);
    }

    Expected<HttpResponseMessage> patch(
        std::string_view target, std::string_view body,
        std::string_view content_type = "application/octet-stream") {
        return request(HttpMethod::PATCH, target, body, content_type);
    }

    // `delete` is a keyword, so the entry point keeps the three-letter spelling the
    // C++ standard library uses for the same problem.
    Expected<HttpResponseMessage> del(std::string_view target) {
        return request(HttpMethod::DEL, target, {}, {});
    }

    Expected<HttpResponseMessage> options(std::string_view target) {
        return request(HttpMethod::OPTIONS, target, {}, {});
    }

    // Generic request entry point. `body` is sent as-is when non-empty; no
    // method has its body stripped here. `content_type` only applies when a
    // body is sent. A 3xx that names a destination is followed unless the options
    // turn that off.
    Expected<HttpResponseMessage> request(HttpMethod method, std::string_view target,
                                          std::string_view body = {},
                                          std::string_view content_type = {}) {
        if (method.empty()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // The same classification the server parses with, so a target this client
        // sends is one the server would accept: origin, absolute, authority or asterisk.
        HttpRequest probe;
        if (!classify_http_target(target, probe)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // Custom headers are written as given, so they are held to the grammar the
        // response parser already enforces. A caller-supplied Content-Length has to agree
        // with the bytes this call carries: a second source of the same number can only
        // disagree, and an agreeing one is written once. A caller-supplied
        // Transfer-Encoding has no meaning here, because framing follows the body argument.
        for (const auto& [name, value] : custom_headers_) {
            if (!is_http_token(name) || !is_http_field_value(value)) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (HttpRequest::equals_ignore_case(name, "transfer-encoding")) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (HttpRequest::equals_ignore_case(name, "content-length") &&
                !length_header_matches(value, body)) {
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
        if (!options_.follow_redirects) {
            return send_once(method, target, body, content_type);
        }
        return follow_redirects(method, target, body, content_type);
    }

    void close() noexcept {
        transport_.reset();
        incoming_.clear();
        reusable_ = false;
    }

    // Requests served on a socket that was already open. Zero after each close, and what
    // a test reads to tell reuse from a second dial.
    std::uint64_t reused_request_count() const noexcept { return reused_requests_; }

private:
    // Whether a caller-written Content-Length names exactly the bytes this call carries.
    static bool length_header_matches(std::string_view value, std::string_view body) noexcept {
        if (value.empty()) {
            return false;
        }
        std::size_t parsed = 0;
        for (const char character : value) {
            if (character < '0' || character > '9') {
                return false;
            }
            parsed = parsed * 10 + static_cast<std::size_t>(character - '0');
            if (parsed > body.size()) {
                return false;
            }
        }
        return parsed == body.size();
    }

    static bool is_redirect_status(int status) noexcept {
        return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
    }

    // 303 turns everything but HEAD into a GET; 301 and 302 do that for POST, which is
    // what every browser and curl settled on. 307 and 308 keep the request as it was,
    // body included, because replaying it verbatim is what the status asks for.
    static bool redirect_rewrites_to_get(int status, HttpMethod method) noexcept {
        if (!method.known()) {
            // An extension method keeps its shape: guessing that `PROPFIND` should become
            // a GET would change what the request means.
            return false;
        }
        if (status == 303) {
            return method != HttpMethod::HEAD;
        }
        return (status == 301 || status == 302) && method == HttpMethod::POST;
    }

    // Turns a Location value into the target to send next. Only origin-form and plain
    // http on this client's own authority are followed: this client is bound to one
    // host:port, and silently dialling another would contradict that contract.
    Expected<std::string> followable_target(std::string_view location) const {
        HttpRequest probe;
        if (!classify_http_target(location, probe)) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        if (probe.target_form == HttpTargetForm::ORIGIN_FORM) {
            return std::string(location);
        }
        if (probe.target_form != HttpTargetForm::ABSOLUTE_FORM) {
            return ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN;
        }
        // `https://` is a different scheme and, for this client, a different transport.
        constexpr std::string_view HTTP_PREFIX = "http://";
        if (location.size() <= HTTP_PREFIX.size() ||
            location.substr(0, HTTP_PREFIX.size()) != HTTP_PREFIX) {
            return ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN;
        }
        const std::string_view rest = location.substr(HTTP_PREFIX.size());
        const std::size_t slash = rest.find('/');
        const std::string_view authority =
            slash == std::string_view::npos ? rest : rest.substr(0, slash);
        std::string_view host = authority;
        std::uint32_t port = 80;
        const std::size_t colon = authority.find_last_of(':');
        if (colon != std::string_view::npos) {
            host = authority.substr(0, colon);
            const std::string_view port_text = authority.substr(colon + 1);
            if (port_text.empty()) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            port = 0;
            for (const char character : port_text) {
                if (character < '0' || character > '9') {
                    return ErrorCode::HTTP_MALFORMED_RESPONSE;
                }
                port = port * 10 + static_cast<std::uint32_t>(character - '0');
                if (port > 65535) {
                    return ErrorCode::HTTP_MALFORMED_RESPONSE;
                }
            }
        }
        if (host.empty() || host != std::string_view(host_) || port != port_) {
            return ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN;
        }
        if (slash == std::string_view::npos) {
            return std::string("/");
        }
        return std::string(rest.substr(slash));
    }

    Expected<HttpResponseMessage> follow_redirects(HttpMethod method, std::string_view target,
                                                   std::string_view body,
                                                   std::string_view content_type) {
        std::string current_target(target);
        HttpMethod current_method = method;
        std::string current_body(body);
        std::string current_type(content_type);
        // Revisiting a target means the chain does not terminate; the budget alone would
        // catch it too, but only after spending every hop on the same two URLs.
        std::unordered_set<std::string> visited{current_target};
        for (std::size_t hop = 0;; ++hop) {
            Expected<HttpResponseMessage> response =
                send_once(current_method, current_target, current_body, current_type);
            if (!response.has_value() || !is_redirect_status(response->status)) {
                return response;
            }
            const std::string* location = response->header("location");
            if (location == nullptr || location->empty()) {
                // A 3xx that names no destination is not a redirect to follow.
                return response;
            }
            if (hop >= options_.max_redirects) {
                return ErrorCode::HTTP_TOO_MANY_REDIRECTS;
            }
            const Expected<std::string> next = followable_target(*location);
            if (!next.has_value()) {
                return next.error();
            }
            if (!visited.insert(next.value()).second) {
                return ErrorCode::HTTP_TOO_MANY_REDIRECTS;
            }
            if (redirect_rewrites_to_get(response->status, current_method)) {
                current_method = HttpMethod::GET;
                current_body.clear();
                current_type.clear();
            }
            current_target = next.value();
        }
    }

    // One exchange on this client's own endpoint: dial unless a socket is already
    // reusable, write the request, read one response, and close when the framing says
    // the socket must not be reused.
    Expected<HttpResponseMessage> send_once(HttpMethod method, std::string_view target,
                                            std::string_view body, std::string_view content_type) {
        if (transport_ != nullptr && reusable_) {
            ++reused_requests_;
        } else {
            // Anything left over from an earlier connection is not this response's bytes.
            close();
            const Expected<void> connected = connect_transport();
            if (!connected.has_value()) {
                return connected.error();
            }
        }

        const Expected<std::string> built = build_request(method, target, body, content_type);
        if (!built.has_value()) {
            return built.error();
        }
        const std::string& wire = built.value();
        const Clock::time_point write_deadline =
            Clock::now() + std::chrono::milliseconds(options_.write_timeout_ms);
        const Expected<void> sent = send_all(BufferView(wire), write_deadline);
        if (!sent.has_value()) {
            close();
            return sent.error();
        }

        Expected<HttpResponseMessage> response = receive_response(method);
        if (!response.has_value()) {
            close();
            return response;
        }
        // receive_response() decides reuse from the framing and the peer's own header;
        // when it says no, the socket goes back right here rather than at the next request.
        if (!reusable_) {
            close();
        }
        return response;
    }

    bool has_custom_header(std::string_view name) const noexcept {
        for (const auto& entry : custom_headers_) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                return true;
            }
        }
        return false;
    }

    // Dials the host: a literal as-is, a name through the bounded cache. Every answer is
    // tried in order, because one unreachable replica should not hide the ones behind it;
    // an address the socket layer cannot use is skipped rather than dialled and failed.
    Expected<void> connect_transport() {
        if (can_dial(host_, port_)) {
            return connect_one(host_, port_);
        }
        const Expected<EndpointSet> resolved = resolver_.resolve(host_, port_);
        if (!resolved.has_value()) {
            return resolved.error();
        }
        ErrorCode last = ErrorCode::ADDRESS_INVALID;
        bool tried = false;
        for (const Endpoint& endpoint : resolved.value()) {
            if (!can_dial(endpoint.address, endpoint.port)) {
                continue;
            }
            tried = true;
            const Expected<void> attempt = connect_one(endpoint.address, endpoint.port);
            if (attempt.has_value()) {
                return attempt;
            }
            last = attempt.error();
        }
        return tried ? last : ErrorCode::ADDRESS_INVALID;
    }

    Expected<void> connect_one(std::string_view ip, std::uint16_t port) {
        const auto address = make_socket_address(ip, port);
        if (!address.has_value()) {
            return ErrorCode::ADDRESS_INVALID;
        }

        auto socket = create_tcp_socket(address->family());
        if (!socket.has_value()) {
            return ErrorCode::SOCKET_IO_ERROR;
        }
        FdGuard guard = std::move(*socket);
        const NativeSocket fd = guard.get();

        // The dial is the transport's, the vocabulary is this client's: a refused port and an
        // unreachable host are different answers to a caller asking why its request failed.
        const DialResult dial = dial_socket(fd, *address, options_.connect_timeout_ms);
        if (dial.status == DialResult::Status::TIMED_OUT) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (dial.status == DialResult::Status::FAILED) {
            return detail::classify_connect_errno(dial.error);
        }
        (void)set_socket_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);
        return adopt(std::move(guard));
    }

    // Wraps a connected descriptor in the byte stream this client talks through. The
    // handshake a TLS context owes runs on the first read or write, driven by the same
    // poll this client already does, so a dial that succeeds is still a dial that can
    // fail later — and it fails through the same error path as any other write.
    Expected<void> adopt(FdGuard socket) {
        // Where the record layer comes from: the [tls] section this client carries, or a context
        // handed over directly. Asked per connection, so a reload reaches the next dial, and
        // refused here rather than mid-handshake when the two sources disagree.
        const auto wired = resolve_tls(tls_, custom_layer(), tls::Endpoint::connect(host_));
        if (!wired) {
            return wired.error();
        }
        if (wired.value() != nullptr) {
            transport_ = (*wired.value())(std::move(socket));
        } else {
            transport_ = std::make_unique<PlainTransport>(std::move(socket));
        }
        if (transport_ == nullptr || !is_valid_native_socket(transport_->fd())) {
            transport_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        reusable_ = options_.keep_alive_enabled;
        return make_ok();
    }

    bool wait_ready(short events, const Clock::time_point& deadline) {
        for (;;) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (remaining <= 0) {
                return false;
            }
            const int timeout = remaining > 1000 ? 1000 : static_cast<int>(remaining);
            const int ready =
                wait_socket_ready(transport_->fd(), events == POLLIN, events == POLLOUT, timeout);
            if (ready > 0) {
                return true;
            }
            if (ready == 0) {
                return false;
            }
            if (socket_error_interrupted(::tinyrpc::net::internal::last_socket_error())) {
                continue;
            }
            return false;
        }
    }

    Expected<void> send_all(BufferView data, const Clock::time_point& deadline) {
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::ptrdiff_t sent =
                transport_->write(BufferView(data.data() + offset, data.size() - offset));
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            // 0 is "the stream cannot take more right now" (a record still being flushed, a
            // handshake in progress) whatever a platform error about a call that never
            // reached the socket would have said. A negative answer is classified by the
            // transport first, and by the platform error only when it has no verdict of its own.
            const IoStatus status =
                sent == 0 ? IoStatus::WOULD_BLOCK
                          : ::tinyrpc::net::internal::io_status_after(
                                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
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
            const std::ptrdiff_t received =
                transport_->read(MutableBufferView(chunk, sizeof(chunk)));
            if (received > 0) {
                incoming.append(chunk, static_cast<std::size_t>(received));
                return make_ok();
            }
            if (received == 0) {
                peer_closed = true;
                return make_ok();
            }
            const IoStatus status = ::tinyrpc::net::internal::io_status_after(
                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
                if (!wait_ready(POLLIN, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            if (status == IoStatus::PEER_CLOSED) {
                peer_closed = true;
                return make_ok();
            }
            return ErrorCode::IO_ERROR;
        }
    }

    Expected<std::string> build_request(HttpMethod method, std::string_view target,
                                        std::string_view body,
                                        std::string_view content_type) const {
        std::string output;
        output.reserve(128 + body.size());
        output += method.token;
        output += ' ';
        output += target;
        output += " HTTP/1.1\r\n";

        // An absolute-form target names its own authority, and a request whose Host
        // disagrees with the line above it is a different request. A caller-supplied Host
        // wins over both, and is written by the loop below.
        HttpRequest probe;
        const bool absolute = classify_http_target(target, probe) &&
                              probe.target_form == HttpTargetForm::ABSOLUTE_FORM;
        if (!has_custom_header("host")) {
            output += "Host: ";
            if (absolute) {
                output += probe.authority;
            } else {
                output += bracketed_host(host_);
                output += ':';
                output += std::to_string(port_);
            }
            output += "\r\n";
        }
        if (!has_custom_header("user-agent")) {
            output += "User-Agent: tinyrpc-http-client/1.0\r\n";
        }
        // Only what this client can undo: the advertisement is derived from the decoders
        // rather than configured beside them, so "asked for something it cannot read" is not
        // a state this client can reach.
        if (!options_.content_coding.decoders.empty() && !has_custom_header("accept-encoding")) {
            std::vector<std::string_view> names;
            names.reserve(options_.content_coding.decoders.size());
            for (const auto& entry : options_.content_coding.decoders) {
                names.emplace_back(entry.first);
            }
            output += "Accept-Encoding: ";
            output += internal::format_accept_encoding(names);
            output += "\r\n";
        }
        if (!has_custom_header("connection")) {
            output += options_.keep_alive_enabled ? "Connection: keep-alive\r\n"
                                                  : "Connection: close\r\n";
        }
        // The call this thread is inside, in the form another implementation reads. A header
        // the caller set wins: it has already said what belongs on this wire.
        const trace::TraceParent* ambient = trace::current_parent();
        if (ambient != nullptr && ambient->valid() && !has_custom_header("traceparent")) {
            output += "traceparent: ";
            output += trace::format_traceparent(*ambient);
            output += "\r\n";
            if (!has_custom_header("tracestate") &&
                trace::tracestate_acceptable(ambient->tracestate)) {
                output += "tracestate: ";
                output += ambient->tracestate;
                output += "\r\n";
            }
        }
        for (const auto& entry : custom_headers_) {
            output += entry.first;
            output += ": ";
            output += entry.second;
            output += "\r\n";
        }
        // One decision, read twice: the head names the framing and the body is written in it,
        // and a head that promised a length while the body arrived in chunks would be two
        // different requests on one wire.
        const bool chunked_upload =
            options_.chunked_upload && !body.empty() && !has_custom_header("transfer-encoding");
        if (!body.empty()) {
            if (!has_custom_header("content-type")) {
                const std::string_view type =
                    content_type.empty() || !is_http_field_value(content_type)
                        ? std::string_view("application/octet-stream")
                        : content_type;
                output += "Content-Type: ";
                output += type;
                output += "\r\n";
            }
            if (!has_custom_header("content-length") && !chunked_upload) {
                output += "Content-Length: ";
                output += std::to_string(body.size());
                output += "\r\n";
            }
        }
        if (chunked_upload) {
            // Framed by the same writer the server decodes with, so the two cannot disagree
            // about where a chunk ends.
            output += "Transfer-Encoding: chunked\r\n";
        }
        output += "\r\n";
        if (chunked_upload) {
            BodyWriter writer{FramingPolicy::CHUNKED};
            const Expected<void> written = writer.write(body);
            if (!written) {
                return written.error();
            }
            const Expected<void> ended = writer.finish();
            if (!ended) {
                return ended.error();
            }
            output += writer.pending();
        } else {
            output += body;
        }
        return output;
    }

    // The final answer, past any interim ones: a `100` while a body uploads, a `103` with
    // hints. They are read and dropped rather than handed back, because a caller that received
    // an interim answer as its answer would act on a document the peer never sent.
    Expected<HttpResponseMessage> receive_response(HttpMethod method) {
        for (std::size_t interim = 0; interim < HTTP_MAX_INTERIM_RESPONSES; ++interim) {
            Expected<HttpResponseMessage> response = receive_one_response(method);
            if (!response.has_value()) {
                return response;
            }
            if (response.value().status >= 200 || response.value().status == 101) {
                return response;
            }
        }
        // A peer that kept answering "not yet" has not answered. Bounded so the wait ends.
        return ErrorCode::HTTP_MALFORMED_RESPONSE;
    }

    // One head and the body it announces, interim or final.
    Expected<HttpResponseMessage> receive_one_response(HttpMethod method) {
        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.read_timeout_ms);

        for (;;) {
            if (incoming_.as_string_view().find("\r\n\r\n") != std::string_view::npos) {
                break;
            }
            if (incoming_.size() > options_.limits.max_header_size) {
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
        // The peek in the loop above only bounds a head that has not finished arriving;
        // one that did arrive whole still has to fit, or the limit would be advisory.
        if (header_end + 4 > options_.limits.max_header_size) {
            return ErrorCode::HTTP_HEADER_TOO_LARGE;
        }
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
        // Read out here, not later: every view into the buffer dies with the next read, and a
        // body larger than the buffer takes several. The one bit the reuse rule needs from the
        // version is copied now, while the bytes are still the ones that arrived.
        const bool http_1_0 = version[7] == '0';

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
        bool unsupported_coding = false;
        // Kept as text and parsed once the head is done: the codings were applied in the order
        // the field lists them, so the order is part of the answer and cannot be flattened into
        // "any coding at all".
        std::string content_encoding;

        std::size_t offset = line_end == std::string_view::npos ? head.size() : line_end + 2;
        while (offset < head.size()) {
            const std::size_t next = head.find("\r\n", offset);
            const std::string_view line = head.substr(
                offset, next == std::string_view::npos ? head.size() - offset : next - offset);
            offset = next == std::string_view::npos ? head.size() : next + 2;
            if (line.empty()) {
                continue;
            }
            if (response.headers.size() >= options_.limits.max_header_count) {
                return ErrorCode::HTTP_TOO_MANY_HEADERS;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            const std::string_view name = line.substr(0, colon);
            const std::string_view value = trim(line.substr(colon + 1));
            if (!is_http_token(name) || !is_http_field_value(value)) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            if (HttpRequest::equals_ignore_case(name, "transfer-encoding")) {
                // Chunked is decoded below. Any other coding (gzip, deflate, ...) is a
                // layer this client does not undo, and handing the caller a body it thinks
                // is plain while it is still compressed is worse than saying so.
                std::size_t cursor = 0;
                while (cursor < value.size()) {
                    const std::size_t comma = value.find(',', cursor);
                    const std::string_view token = trim(
                        value.substr(cursor, comma == std::string_view::npos ? value.size() - cursor
                                                                             : comma - cursor));
                    if (HttpRequest::equals_ignore_case(token, "chunked")) {
                        chunked = true;
                    } else if (!token.empty() &&
                               !HttpRequest::equals_ignore_case(token, "identity")) {
                        unsupported_coding = true;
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
            } else if (HttpRequest::equals_ignore_case(name, "content-encoding")) {
                if (!content_encoding.empty()) {
                    content_encoding.append(", ");
                }
                content_encoding.append(value);
            }
            response.headers.emplace_back(std::string(name), std::string(value));
        }

        // A `101` answer upgrades the connection to another protocol; the client has no
        // handshake to continue with, so refuse it explicitly. Anything else in the 1xx range
        // says the final answer is still coming: read past it, because handing an interim
        // document back as the answer would describe a response the peer never meant as its last.
        if (status == 101) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }
        if (status >= 100 && status < 200) {
            incoming_.consume(header_end + 4);
            response.body.clear();
            return response;
        }
        if (unsupported_coding) {
            return ErrorCode::HTTP_PROTOCOL_UNSUPPORTED;
        }

        // 204, 205 and 304 carry no body whatever their headers say, and reading one would
        // block on bytes that are never coming -- 205 only names a length of zero. A HEAD
        // response is bodyless by definition, even when it advertises the Content-Length of
        // the body it did not send.
        const bool bodyless = status == codes::NO_CONTENT.code ||
                              status == codes::RESET_CONTENT.code ||
                              status == codes::NOT_MODIFIED.code || method == HttpMethod::HEAD;
        // Neither bodyless nor length-delimited: RFC 9112 reads such a body until the peer
        // closes. That is the HTTP/1.0 shape and the shape of anything written by hand, and
        // refusing it dropped bytes the peer did send.
        if (!bodyless && !chunked && !has_content_length) {
            const std::size_t body_start = header_end + 4;
            for (;;) {
                if (incoming_.size() > body_start + options_.limits.max_body_size) {
                    return ErrorCode::HTTP_BODY_TOO_LARGE;
                }
                bool peer_closed = false;
                const Expected<void> got = recv_into(incoming_, peer_closed, deadline);
                if (!got.has_value()) {
                    return got.error();
                }
                if (peer_closed) {
                    break;
                }
            }
            response.body = incoming_.as_string_view().substr(body_start);
            incoming_.clear();
            // The body ended where the peer closed, so there is no socket left to reuse.
            reusable_ = false;
            const Expected<void> decoded = decode_body(response, content_encoding);
            if (!decoded.has_value()) {
                return decoded.error();
            }
            return response;
        }
        const std::size_t body_start = header_end + 4;
        if (bodyless) {
            response.body.clear();
            incoming_.consume(body_start);
        } else if (chunked) {
            HttpTrailerList trailers;
            Expected<std::string> decoded = decode_chunked(body_start, deadline, trailers);
            if (!decoded.has_value()) {
                return decoded.error();
            }
            response.body = std::move(decoded.value());
            response.trailers.reserve(trailers.size());
            for (auto& field : trailers) {
                response.trailers.emplace_back(std::move(field.first), std::move(field.second));
            }
        } else {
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
            incoming_.consume(body_start + content_length);
        }

        // Reuse needs both halves of the answer to agree: the client asked for it, the
        // framing is length-delimited (chunked or Content-Length, not "read until the
        // peer closes"), and the peer did not say close.
        const bool framed = bodyless || chunked || has_content_length;
        reusable_ = options_.keep_alive_enabled && framed &&
                    connection_allows_reuse(http_1_0, response.headers);
        const Expected<void> decoded = decode_body(response, content_encoding);
        if (!decoded.has_value()) {
            return decoded.error();
        }
        return response;
    }

    // Undoes the codings a peer named, in the reverse of the order it applied them. A coding
    // this client has no decoder for is refused rather than handed back labelled plain: the
    // caller would put bytes it cannot read somewhere that expects text, and the failure would
    // surface far from its cause. The header goes away with the coding -- it described the
    // bytes that arrived, and once they are decoded it describes nothing.
    Expected<void> decode_body(HttpResponseMessage& response, std::string_view header) const {
        const std::vector<std::string_view> layers = internal::parse_content_encoding(header);
        if (layers.empty()) {
            return {};
        }
        // The header described the bytes that arrived. Whether they are decoded here or there
        // were none, it no longer describes what the caller holds, and leaving it would invite
        // a second decode over a body that is already plain. `Content-Length` goes with it for
        // the same reason: it counted the bytes on the wire, and the body the caller now holds
        // is a different length.
        response.headers.erase(std::remove_if(response.headers.begin(), response.headers.end(),
                                              [](const std::pair<std::string, std::string>& entry) {
                                                  return HttpRequest::equals_ignore_case(
                                                             entry.first, "content-encoding") ||
                                                         HttpRequest::equals_ignore_case(
                                                             entry.first, "content-length");
                                              }),
                               response.headers.end());
        // A bodyless status or a zero length body may still name a coding; undoing it over no
        // bytes is not an error, and a decoder handed an empty block would rightly refuse it.
        if (response.body.empty()) {
            return {};
        }
        for (auto layer = layers.rbegin(); layer != layers.rend(); ++layer) {
            if (HttpRequest::equals_ignore_case(*layer, "identity")) {
                continue;
            }
            const codec::Compressor* decoder = find_decoder(*layer);
            if (decoder == nullptr) {
                return ErrorCode::HTTP_UNSUPPORTED_CONTENT_CODING;
            }
            Buffer plain;
            const Expected<void> step =
                decoder->decompress(BufferView(std::string_view{response.body}),
                                    options_.content_coding.max_decoded_body_size, plain);
            if (!step.has_value()) {
                return step.error();
            }
            response.body.assign(reinterpret_cast<const char*>(plain.data()), plain.size());
        }
        return {};
    }

    // The decoder for one coding token, or null when this client was not given one. Compared
    // case-insensitively because codings are tokens, not case-sensitive names.
    const codec::Compressor* find_decoder(std::string_view coding) const {
        for (const auto& entry : options_.content_coding.decoders) {
            if (HttpRequest::equals_ignore_case(entry.first, coding)) {
                return entry.second.get();
            }
        }
        return nullptr;
    }

    // Whether the peer's `Connection` header keeps the socket open, applying the two
    // protocol defaults: HTTP/1.1 reuses unless told to close, HTTP/1.0 closes unless
    // told to keep alive. The version arrives as the one bit this rule needs and not as the
    // text it was read from: that text is a view into the read buffer, and a body larger than
    // the buffer is read in several appends, each of which frees the bytes behind the view.
    static bool connection_allows_reuse(
        bool http_1_0, const std::vector<std::pair<std::string, std::string>>& headers) {
        bool saw_keep_alive = false;
        for (const auto& entry : headers) {
            if (!HttpRequest::equals_ignore_case(entry.first, "connection")) {
                continue;
            }
            std::size_t cursor = 0;
            while (cursor < entry.second.size()) {
                const std::size_t comma = entry.second.find(',', cursor);
                const std::size_t end = comma == std::string::npos ? entry.second.size() : comma;
                // Trim a view of the header value, not of a temporary `substr`: a
                // `std::string` temporary would die at the end of this statement and the
                // token would point into freed stack.
                const std::string_view token =
                    trim(std::string_view(entry.second).substr(cursor, end - cursor));
                if (HttpRequest::equals_ignore_case(token, "close")) {
                    return false;
                }
                if (HttpRequest::equals_ignore_case(token, "keep-alive")) {
                    saw_keep_alive = true;
                }
                if (comma == std::string::npos) {
                    break;
                }
                cursor = comma + 1;
            }
        }
        if (http_1_0) {
            return saw_keep_alive;
        }
        return true;
    }

    // Reads one CRLF-terminated line starting at `from`, pulling bytes until it is whole.
    Expected<std::string_view> read_line(std::size_t from, const Clock::time_point& deadline) {
        for (;;) {
            const std::size_t end = incoming_.as_string_view().find("\r\n", from);
            if (end != std::string_view::npos) {
                return incoming_.as_string_view().substr(from, end - from);
            }
            if (incoming_.size() - from > options_.limits.max_header_size) {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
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
    }

    static Expected<std::size_t> parse_chunk_size(std::string_view line) {
        // A chunk extension is legal and carries no meaning here.
        const std::size_t semicolon = line.find(';');
        if (semicolon != std::string_view::npos) {
            line = line.substr(0, semicolon);
        }
        line = trim(line);
        if (line.empty() || line.size() > 16) {
            return ErrorCode::HTTP_MALFORMED_RESPONSE;
        }
        std::size_t value = 0;
        for (const char character : line) {
            std::size_t digit = 0;
            if (character >= '0' && character <= '9') {
                digit = static_cast<std::size_t>(character - '0');
            } else if (character >= 'a' && character <= 'f') {
                digit = static_cast<std::size_t>(character - 'a') + 10;
            } else if (character >= 'A' && character <= 'F') {
                digit = static_cast<std::size_t>(character - 'A') + 10;
            } else {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            value = value * 16 + digit;
            if (value > HTTP_MAX_RESPONSE_SIZE) {
                return ErrorCode::HTTP_BODY_TOO_LARGE;
            }
        }
        return value;
    }

    // Decodes a chunked body that starts at `start`, reading as much as it needs. The trailers
    // after the zero chunk are collected rather than dropped: they are not part of the body,
    // but they are part of the answer, and leaving them in the buffer would corrupt the next
    // response on a reused socket.
    Expected<std::string> decode_chunked(std::size_t start, const Clock::time_point& deadline,
                                         HttpTrailerList& trailers) {
        std::string body;
        std::size_t cursor = start;
        for (;;) {
            Expected<std::string_view> line = read_line(cursor, deadline);
            if (!line.has_value()) {
                return line.error();
            }
            Expected<std::size_t> size = parse_chunk_size(line.value());
            if (!size.has_value()) {
                return size.error();
            }
            cursor += line.value().size() + 2;
            if (size.value() == 0) {
                // Trailers: zero or more header lines, ended by an empty one.
                std::size_t trailer_bytes = 0;
                for (;;) {
                    Expected<std::string_view> trailer = read_line(cursor, deadline);
                    if (!trailer.has_value()) {
                        return trailer.error();
                    }
                    cursor += trailer.value().size() + 2;
                    trailer_bytes += trailer.value().size() + 2;
                    if (trailer.value().empty()) {
                        break;
                    }
                    if (trailer_bytes > HTTP_MAX_TRAILER_BYTES ||
                        trailers.size() >= options_.limits.max_header_count) {
                        return ErrorCode::HTTP_TOO_MANY_HEADERS;
                    }
                    const std::size_t colon = trailer.value().find(':');
                    if (colon == std::string_view::npos) {
                        return ErrorCode::HTTP_MALFORMED_RESPONSE;
                    }
                    const std::string_view name = trim(trailer.value().substr(0, colon));
                    const std::string_view value = trim(trailer.value().substr(colon + 1));
                    if (!is_http_token(name) || !is_http_field_value(value)) {
                        return ErrorCode::HTTP_MALFORMED_RESPONSE;
                    }
                    trailers.emplace_back(std::string(name), std::string(value));
                }
                incoming_.consume(cursor);
                return body;
            }
            if (body.size() + size.value() > HTTP_MAX_RESPONSE_SIZE) {
                return ErrorCode::HTTP_BODY_TOO_LARGE;
            }
            // The chunk and the CRLF that terminates it.
            const std::size_t need = cursor + size.value() + 2;
            while (incoming_.size() < need) {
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
            if (text.substr(cursor + size.value(), 2) != "\r\n") {
                return ErrorCode::HTTP_MALFORMED_RESPONSE;
            }
            body.append(text.substr(cursor, size.value()));
            cursor = need;
        }
    }

    std::string host_;
    std::uint16_t port_ = 0;
    HttpClientOptions options_;
    std::vector<std::pair<std::string, std::string>> custom_headers_;
    std::shared_ptr<tls::Context> tls_context_;
    // The [tls] section as handed over. At most one of it and `tls_context_` governs a dial, which
    // `resolve_tls` enforces in `adopt()`.
    tinyrpc::tls::Assembly tls_;

    // The context handed over directly, in the shape `resolve_tls` takes it.
    tls::Custom custom_layer() const {
        return tls_context_ != nullptr ? tls::Custom::from_context(tls_context_) : tls::Custom{};
    }
    // Name answers are cached here, so a long-lived client does not call getaddrinfo per
    // request. The cache is this client's own: a second client with a different view of
    // DNS is a legitimate case (a test, a blue/green deployment).
    Resolver resolver_;
    std::unique_ptr<Transport> transport_;
    Buffer incoming_;
    // Set per response: whether the socket may serve the next request. A framing we
    // could not size, or a peer that said close, ends it.
    bool reusable_ = false;
    std::uint64_t reused_requests_ = 0;
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_CLIENT_HPP
