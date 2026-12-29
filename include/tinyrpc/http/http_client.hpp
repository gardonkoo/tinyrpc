#ifndef TINYRPC_HTTP_HTTP_CLIENT_HPP
#define TINYRPC_HTTP_HTTP_CLIENT_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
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
#include "tinyrpc/http/internal/response_reader.hpp"
#include "tinyrpc/net/internal/client_endpoint.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/tls.hpp"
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
// object skips the dial. A host may be a name (resolved off the loop through the bounded
// cache, IPv4 answers only, each tried in order) or an IPv4 literal. A TLS context, when
// given, drives the record layer underneath; the parser above never sees a difference. All
// failures travel through `Expected<T, ErrorCode>`, the client never throws.
//
// The socket is not this object's: it belongs to a loop thread (`net::internal::ClientLoop`)
// that dials, writes and reads on its own, and the calling thread hands work over and waits
// on a completion counter. That is what lets a client be used from a thread that must not
// block in a socket call -- a reactor, an accept loop, a metrics pusher -- and it is what
// makes a name resolution, a dial and a response all meet the same deadline. `request()`
// still returns the answer synchronously, because the caller asked for one; the difference
// is where the waiting happens.
//
// Supported request shapes: any method token with an optional Content-Length
// body; `get`, `post` and the other standard methods are conveniences over the
// same path. Caller supplied
// headers may override the default Host / User-Agent / Connection entries.
// Supported response shapes: status line + headers + a Content-Length or
// chunked framed body. HTTP/1.1 upgrades (101 Switching Protocols) are rejected
// with HTTP_PROTOCOL_UNSUPPORTED instead of being silently truncated.
class HttpClient : private net::internal::EndpointOwner {
public:
    using Clock = std::chrono::steady_clock;
    using ReaderStep = http::internal::ResponseReader::Step;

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

    ~HttpClient() override { close(); }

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
        // This client waits for its answer on the thread it was called from. Called from its own
        // loop -- a request built inside a callback -- that wait would be on itself, so it is
        // refused instead of deadlocking.
        if (endpoint_ != nullptr && endpoint_->in_loop()) {
            return ErrorCode::WOULD_BLOCK;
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

    // Drops the connection, if one is open. The teardown happens on the loop, so this returns
    // before the descriptor is gone; the next request that needs a socket dials again and gets
    // one that exists.
    void close() noexcept {
        if (endpoint_ != nullptr) {
            endpoint_->close();
        }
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

    // One exchange on this client's own endpoint: open a connection unless the open one may
    // still be used, hand the request over, and wait for the loop to publish the answer.
    Expected<HttpResponseMessage> send_once(HttpMethod method, std::string_view target,
                                            std::string_view body, std::string_view content_type) {
        Expected<std::string> built = build_request(method, target, body, content_type);
        if (!built.has_value()) {
            return built.error();
        }

        if (endpoint_ != nullptr && endpoint_->connected()) {
            ++reused_requests_;
        } else {
            const Expected<void> connected = open_endpoint();
            if (!connected.has_value()) {
                return connected.error();
            }
        }

        const Clock::time_point read_deadline =
            Clock::now() + std::chrono::milliseconds(options_.read_timeout_ms);
        stage_.store(static_cast<int>(Stage::Idle), std::memory_order_release);
        // The reader is built here and installed on the loop before the request is, so the
        // first readable callback already has somewhere to put the bytes. It belongs to the
        // loop from then on: this thread never touches it again, which is what lets a timeout
        // close the endpoint without racing a callback that is still feeding the reader.
        const std::uint64_t deadline_ms =
            net::internal::ClientLoop::now_ms() + options_.read_timeout_ms;
        const Expected<void> installed = endpoint_->run([this, method, deadline_ms]() {
            reader_ = std::make_unique<http::internal::ResponseReader>(options_.limits, method);
            reading_deadline_ms_ = deadline_ms;
            stage_.store(static_cast<int>(Stage::Reading), std::memory_order_release);
        });
        if (!installed.has_value()) {
            return installed.error();
        }
        const Expected<void> sent = endpoint_->send(std::move(built.value()));
        if (!sent.has_value()) {
            endpoint_->close();
            return sent.error();
        }

        std::uint64_t seen = endpoint_->progress();
        for (;;) {
            if (stage_.load(std::memory_order_acquire) == static_cast<int>(Stage::Finished)) {
                break;
            }
            if (!endpoint_->wait(seen, read_deadline)) {
                // Out of time: the answer is not arriving inside the budget this client was
                // given. The loop is told to drop the attempt, and the reader dies there,
                // where it was last touched.
                endpoint_->close();
                return ErrorCode::CONNECTION_TIMEOUT;
            }
            seen = endpoint_->progress();
        }

        HttpResponseMessage response;
        std::string encoding;
        bool reusable = false;
        ErrorCode error = ErrorCode::OK;
        {
            std::lock_guard<std::mutex> guard(exchange_mutex_);
            response = std::move(exchange_response_);
            exchange_response_ = HttpResponseMessage{};
            encoding = exchange_encoding_;
            exchange_encoding_.clear();
            reusable = exchange_reusable_;
            error = exchange_error_;
            exchange_error_ = ErrorCode::OK;
        }
        if (error != ErrorCode::OK) {
            endpoint_->close();
            return error;
        }
        // Reuse is decided from the bytes on the wire, before decoding rewrites the headers
        // that say so; the loop already made that call and kept it in the mailbox.
        if (!reusable) {
            endpoint_->close();
        }
        const Expected<void> decoded = decode_body(response, encoding);
        if (!decoded.has_value()) {
            endpoint_->close();
            return decoded.error();
        }
        return response;
    }

    // Opens the endpoint's connection, dialling if it is not up. Returns once the stream is
    // connected, or with the reason it never became one: the resolve, the dial and the
    // handshake all ran on the loop against the same deadline, and none of them ran here.
    Expected<void> open_endpoint() {
        if (endpoint_ == nullptr) {
            // The owner half is inherited privately, so the conversion to it happens here
            // rather than through make_unique's own reach into the constructor.
            auto& owner = static_cast<net::internal::EndpointOwner&>(*this);
            endpoint_ =
                std::make_unique<net::internal::ClientEndpoint>(owner, resolver_, host_, port_);
        }
        const Expected<void> opened =
            endpoint_->open(tls_, custom_layer(), options_.connect_timeout_ms);
        if (!opened.has_value()) {
            return opened.error();
        }
        const std::uint64_t attempt = endpoint_->attempt();
        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.connect_timeout_ms);
        std::uint64_t seen = endpoint_->progress();
        for (;;) {
            if (endpoint_->connected()) {
                return make_ok();
            }
            if (endpoint_->failed_attempt() == attempt) {
                const ErrorCode reason = endpoint_->close_reason();
                // A refused port and an unreachable host answer a caller's "why did this
                // fail" differently, and the socket's own error is the only thing that still
                // knows which one it was.
                const int socket_error = endpoint_->socket_error();
                endpoint_->close();
                if (reason != ErrorCode::SOCKET_IO_ERROR) {
                    return reason;  // a deadline or a name the resolver had no answer for
                }
                if (socket_error != 0) {
                    return detail::classify_connect_errno(socket_error);
                }
                // The attempt ended without a socket call saying why: the record layer broke
                // between a socket that connected and a stream that never opened. That is the
                // IO_ERROR this client reported for the same failure when it owned the socket.
                return ErrorCode::IO_ERROR;
            }
            if (!endpoint_->wait(seen, deadline)) {
                endpoint_->close();
                return ErrorCode::CONNECTION_TIMEOUT;
            }
            seen = endpoint_->progress();
        }
    }
    bool has_custom_header(std::string_view name) const noexcept {
        for (const auto& entry : custom_headers_) {
            if (HttpRequest::equals_ignore_case(entry.first, name)) {
                return true;
            }
        }
        return false;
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

    // ---- the loop's side of one exchange -------------------------------------------------

    void on_endpoint_ready(net::internal::ClientEndpoint& endpoint) override {
        // Nothing to do: the caller sends once `connected()` says the stream is up, and the
        // endpoint publishes this milestone itself.
        (void)endpoint;
    }

    void on_endpoint_readable(net::internal::ClientEndpoint& endpoint) override {
        for (;;) {
            http::internal::ResponseReader* reader = reader_.get();
            if (reader == nullptr ||
                stage_.load(std::memory_order_acquire) != static_cast<int>(Stage::Reading)) {
                return;
            }
            std::uint8_t chunk[16384];
            const IoResult got = endpoint.read(MutableBufferView(chunk, sizeof(chunk)));
            if (got.ok()) {
                if (got.bytes <= 0) {
                    return;
                }
                reader->incoming().append(chunk, static_cast<std::size_t>(got.bytes));
                const Expected<ReaderStep> step = advance_reader();
                if (!step.has_value() || step.value() == ReaderStep::Done) {
                    return;  // published, one way or the other
                }
                continue;
            }
            if (got.interrupted()) {
                continue;
            }
            if (got.would_block()) {
                return;
            }
            if (got.peer_closed()) {
                // The peer's end terminates a body framed by it, and leaves every other
                // framing short: the reader knows which one this was.
                if (reader_ != nullptr) {
                    reader_->note_peer_closed();
                }
                (void)advance_reader();
                return;
            }
            // Not a peer close and not a wait: the transport itself broke. That is the same
            // IO_ERROR the blocking client reported from its own read loop.
            fail_exchange(ErrorCode::IO_ERROR);
            return;
        }
    }

    void on_endpoint_closed(net::internal::ClientEndpoint& endpoint, ErrorCode reason) override {
        (void)endpoint;
        if (stage_.load(std::memory_order_acquire) != static_cast<int>(Stage::Reading)) {
            return;  // a teardown after a finished exchange, or one nobody is waiting on
        }
        // Last chance for an answer that arrived whole just before the close was reported.
        if (reader_ != nullptr) {
            reader_->note_peer_closed();
            (void)advance_reader();
            // The reader concluded -- an answer, or its own verdict on a truncated one -- and
            // that verdict is the exchange's: it is not overwritten by the close that follows.
            if (stage_.load(std::memory_order_acquire) == static_cast<int>(Stage::Finished)) {
                return;
            }
        }
        // The reader could not conclude, so the close is what the exchange ended with. A broken
        // transport is IO_ERROR, as it was from the blocking read loop; anything the connection
        // named for itself (a timeout, a refusal) is passed through unchanged.
        ErrorCode mapped = reason;
        if (reason == ErrorCode::OK) {
            mapped = ErrorCode::CONNECTION_CLOSED;
        } else if (reason == ErrorCode::SOCKET_IO_ERROR) {
            mapped = ErrorCode::IO_ERROR;
        }
        fail_exchange(mapped);
    }

    void on_endpoint_tick(net::internal::ClientEndpoint& endpoint, std::uint64_t now) override {
        (void)endpoint;
        if (stage_.load(std::memory_order_acquire) != static_cast<int>(Stage::Reading)) {
            return;
        }
        if (now < reading_deadline_ms_) {
            return;
        }
        // A read that outlived its budget ends on the loop as well, so a caller that stopped
        // waiting does not leave an exchange behind that keeps collecting bytes.
        fail_exchange(ErrorCode::CONNECTION_TIMEOUT);
    }

    // Loop thread. One step of the response, whoever fed it the bytes.
    Expected<ReaderStep> advance_reader() {
        if (reader_ == nullptr) {
            return ReaderStep::NeedBytes;
        }
        const Expected<ReaderStep> step = reader_->advance();
        if (!step.has_value()) {
            fail_exchange(step.error());
            return step;
        }
        if (step.value() == ReaderStep::Done) {
            complete_exchange();
        }
        return step;
    }

    // Loop thread. The answer is whole: publish it and wake the caller.
    void complete_exchange() {
        bool reusable = false;
        HttpResponseMessage response;
        std::string encoding;
        if (reader_ != nullptr) {
            reusable = reader_->allows_reuse(options_.keep_alive_enabled);
            response = std::move(reader_->response());
            encoding = reader_->content_encoding();
            reader_.reset();
        }
        {
            std::lock_guard<std::mutex> guard(exchange_mutex_);
            exchange_response_ = std::move(response);
            exchange_encoding_ = std::move(encoding);
            exchange_reusable_ = reusable;
            exchange_error_ = ErrorCode::OK;
        }
        stage_.store(static_cast<int>(Stage::Finished), std::memory_order_release);
        endpoint_->publish();
    }

    // Loop thread. The attempt ended without an answer.
    void fail_exchange(ErrorCode error) {
        reader_.reset();
        {
            std::lock_guard<std::mutex> guard(exchange_mutex_);
            exchange_response_ = HttpResponseMessage{};
            exchange_encoding_.clear();
            exchange_reusable_ = false;
            exchange_error_ = error;
        }
        stage_.store(static_cast<int>(Stage::Finished), std::memory_order_release);
        endpoint_->publish();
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

    std::string host_;
    std::uint16_t port_ = 0;
    HttpClientOptions options_;
    std::vector<std::pair<std::string, std::string>> custom_headers_;
    std::shared_ptr<tls::Context> tls_context_;
    // The [tls] section as handed over. At most one of it and `tls_context_` governs a dial,
    // which the endpoint's connection refuses at start rather than mid-handshake.
    tinyrpc::tls::Assembly tls_;

    // The context handed over directly, in the shape the connection takes it.
    tls::Custom custom_layer() const {
        return tls_context_ != nullptr ? tls::Custom::from_context(tls_context_) : tls::Custom{};
    }
    // Name answers are cached here, so a long-lived client does not call getaddrinfo per
    // request. The cache is this client's own: a second client with a different view of
    // DNS is a legitimate case (a test, a blue/green deployment). It is read on the loop,
    // where a lookup runs, so the cache never competes with the caller for it.
    Resolver resolver_;

    // The loop and its one connection, created on first use and kept for this object's
    // lifetime: a client used for many requests should not pay a thread start per request.
    std::unique_ptr<net::internal::ClientEndpoint> endpoint_;

    // One exchange, written by the loop and read once by the caller. The stage is the
    // handshake between the two; the mailbox behind it is only in play while the stage says
    // the loop has finished with it.
    enum class Stage {
        Idle,
        Reading,
        Finished,
    };
    std::atomic<int> stage_{static_cast<int>(Stage::Idle)};
    std::mutex exchange_mutex_;
    HttpResponseMessage exchange_response_;
    std::string exchange_encoding_;
    bool exchange_reusable_ = false;
    ErrorCode exchange_error_ = ErrorCode::OK;

    // Loop-only from the moment the request is installed, and destroyed there.
    std::unique_ptr<http::internal::ResponseReader> reader_;
    std::uint64_t reading_deadline_ms_ = 0;

    std::uint64_t reused_requests_ = 0;
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_HTTP_CLIENT_HPP
