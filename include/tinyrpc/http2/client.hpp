#ifndef TINYRPC_HTTP2_CLIENT_HPP
#define TINYRPC_HTTP2_CLIENT_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/frame.hpp"
#include "tinyrpc/http2/internal/grpc_compression.hpp"
#include "tinyrpc/http2/internal/grpc_timeout.hpp"
#include "tinyrpc/http2/internal/headers.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/internal/client_endpoint.hpp"
#include "tinyrpc/net/internal/transport_status.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/alpn.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/base64.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::http2 {

// A gRPC client: one connection carrying many streams, driven by one thread.
//
// The shape is the one a caller who wants to reach a gRPC service from C++ needs, not a
// general purpose HTTP/2 stack. What it does implement is everything a real server will
// exercise: the preface and SETTINGS exchange with its acknowledgement, HPACK on both sides
// with a dynamic table that survives across calls, flow control in both directions (a request
// larger than the peer's 64 KiB window is sent as the window opens, and a response is acked as
// it is consumed), the trailers that carry `grpc-status`, a response header block split across
// CONTINUATION frames, DATA padding, and the percent encoding of `grpc-message`.
//
// A stream is opened, written, ended, cancelled and read as separate verbs, so a request may go
// out in as many pieces as its caller has and the answer may be read when the caller wants it.
// Several streams are in flight at once -- that is what the stream table, the per-stream windows
// and the per-stream resets are for -- and GOAWAY drains the connection rather than ending it, so
// the answers the peer promised still arrive.
//
// What it does not do is decide which thread drives that socket either -- it starts the thread
// itself. The resolve, the dial, the handshake, every read and every write run on one loop this
// client owns (`net::internal::ClientEndpoint`), and a verb called from outside waits on a
// mailbox rather than in `poll()`. That is what makes an h2 client callable from a thread that
// must not block, and what lets several streams of one connection make progress while a caller
// is still assembling the next request.
//
// The verbs may be called from any thread except the loop; each one hands its work over and
// waits for the answer to that work alone, so two callers do not read each other's failures. A
// write that does not fit the peer's flow-control window is scheduled and returns -- "enqueued",
// not "on the wire" -- and the frame goes out when the grant arrives.
//
// What it deliberately leaves out: server push (a client that advertised ENABLE_PUSH=0 cannot be
// sent any), and the extension frames this tree has no use for (PRIORITY hints are read and
// dropped, which is what the protocol asks of them).

// One reply-compression algorithm this client accepts: the name a peer sees in
// `grpc-accept-encoding`, and the decompressor behind it. A name here is a promise this client
// can decode it; a reply compressed with anything else is refused rather than read as text.
struct AcceptedEncoding {
    std::string name;
    std::shared_ptr<const codec::Compressor> compressor;
};

struct ClientOptions {
    std::uint32_t connect_timeout_ms = CLIENT_DEFAULT_CONNECT_TIMEOUT_MS;
    // One budget for the whole call, not per read: a peer that drips a byte at a time must not
    // be able to hold a caller longer than it asked for.
    std::uint32_t request_timeout_ms = CLIENT_DEFAULT_REQUEST_TIMEOUT_MS;
    // Largest message accepted in either direction. The stream may buffer more than this (it
    // carries a five byte prefix and the peer's framing), which is why the two numbers are
    // separate here as well as on the server.
    std::size_t max_message_size = GRPC_MESSAGE_LIMIT;
    // Where an ALPN rejection is counted. Optional: a caller without a registry pays one null
    // check and still gets the log line, which is the part that names the protocol.
    metrics::Registry* metrics = nullptr;

    // Reply compression this client accepts, each entry naming the encoding and carrying the
    // decompressor behind it. The names are what `grpc-accept-encoding` advertises, and a reply
    // that arrives in anything else is refused rather than handed back as text: the peer was
    // told exactly what this client can decode, so a different name is a peer at fault.
    //
    // Injected rather than looked up here because this header is the wire, not the policy: the
    // build's compressor registry lives in the library, and a caller that wants compression says
    // which ones it means.
    std::vector<AcceptedEncoding> accept_encodings;

    // Request compression. Null sends requests as they are and advertises no `grpc-encoding`;
    // setting a compressor without naming its encoding is refused at call time, because the peer
    // would otherwise have to guess how to read the payload.
    std::shared_ptr<const codec::Compressor> request_compressor;
    std::string request_encoding;
};

// One answered call.
struct CallResult {
    GrpcStatus status = GrpcStatus::Ok;
    std::string status_message;
    std::string message;
    // The rich status, when the peer sent `grpc-status-details-bin`: base64 decoded and parsed
    // back into the code, the message and the opaque details. Absent -- the usual case -- means
    // the peer described its answer with the two plain trailers alone.
    std::optional<GrpcStatusDetails> status_details;
    // The trailing header block, so a caller can read a custom trailer without this layer
    // deciding which trailers matter.
    std::vector<std::pair<std::string, std::string>> trailers;
};

class Client : private net::internal::EndpointOwner {
public:
    // A handle to one stream: move only, one owner, driven from the thread that drives this
    // client. It carries the id and nothing else yet -- the body and the answer join it as the
    // streaming paths land -- but it is the thing that decides when a stream is released.
    //
    // The client it points at may be a stack object and is not shared with the handle, so the
    // handle holds a token the client sets false when it goes away. A verb on such a handle
    // answers CONNECTION_CLOSED and stops pointing at the client; without the token the handle
    // would dereference freed memory, which is what a caller that keeps a handle past its client
    // -- through a moved-out stream object, or a lambda that outlived the scope -- does today.
    class StreamHandle {
    public:
        StreamHandle() noexcept = default;
        StreamHandle(StreamHandle&& other) noexcept
            : client_(other.client_),
              stream_id_(other.stream_id_),
              alive_(std::move(other.alive_)),
              owner_lost_(other.owner_lost_) {
            other.client_ = nullptr;
            other.stream_id_ = 0;
        }
        StreamHandle& operator=(StreamHandle&& other) noexcept {
            if (this != &other) {
                abandon();
                client_ = other.client_;
                stream_id_ = other.stream_id_;
                alive_ = std::move(other.alive_);
                owner_lost_ = other.owner_lost_;
                other.client_ = nullptr;
                other.stream_id_ = 0;
            }
            return *this;
        }
        StreamHandle(const StreamHandle&) = delete;
        StreamHandle& operator=(const StreamHandle&) = delete;
        ~StreamHandle() { abandon(); }

        std::uint32_t id() const noexcept { return stream_id_; }
        explicit operator bool() const noexcept { return client_ != nullptr; }

        // Part of the request body. Whatever the caller hands over goes out: what does not fit the
        // peer's window or frame size is sliced here, so a caller does not have to know either.
        Expected<void> send(BufferView data) {
            if (client_ == nullptr) {
                return spent();
            }
            if (owner_gone()) {
                return forget(ErrorCode::CONNECTION_CLOSED);
            }
            return client_->send_stream_data(stream_id_, data);
        }

        // Ends the request body, carrying trailers when the caller has any. After this the stream
        // is half closed here and only the answer is left.
        Expected<void> finish(const std::vector<HeaderField>& trailers = {}) {
            if (client_ == nullptr) {
                return spent();
            }
            if (owner_gone()) {
                return forget(ErrorCode::CONNECTION_CLOSED);
            }
            return client_->send_stream_end(stream_id_, trailers);
        }

        // Waits for the answer, reading this connection until the stream is complete. The stream
        // leaves the table with it, so nothing is left for the handle to abandon afterwards.
        Expected<CallResult> recv() {
            if (client_ == nullptr) {
                return spent();
            }
            if (owner_gone()) {
                return forget(ErrorCode::CONNECTION_CLOSED);
            }
            Client* const client = client_;
            const std::uint32_t stream_id = stream_id_;
            client_ = nullptr;
            stream_id_ = 0;
            return client->receive_stream(stream_id);
        }

        // Tells the peer to stop and takes the stream out of the table here: an answer already on
        // the wire is dropped, which is what cancelling means.
        Expected<void> cancel() {
            if (client_ == nullptr) {
                return spent();
            }
            if (owner_gone()) {
                return forget(ErrorCode::CONNECTION_CLOSED);
            }
            Client* const client = client_;
            const std::uint32_t stream_id = stream_id_;
            client_ = nullptr;
            stream_id_ = 0;
            return client->cancel_stream(stream_id);
        }

    private:
        friend class Client;
        StreamHandle(Client* client, std::uint32_t stream_id,
                     std::shared_ptr<std::atomic<bool>> alive) noexcept
            : client_(client), stream_id_(stream_id), alive_(std::move(alive)) {}

        // A stream whose handle went away is one nobody will read, so the peer is told so. The
        // reset is queued rather than written: a destructor is not a place to wait on a socket,
        // and a write that only partly lands would desync the connection.
        void abandon() noexcept {
            if (client_ != nullptr && !owner_gone()) {
                client_->abandon_stream(stream_id_);
            }
            client_ = nullptr;
            stream_id_ = 0;
            alive_.reset();
        }

        // Whether the client this handle points at has gone away. Read before every verb, so a
        // handle outliving its client reports the connection closed instead of writing through a
        // dead pointer.
        bool owner_gone() const noexcept {
            return alive_ == nullptr || !alive_->load(std::memory_order_acquire);
        }

        // Stops pointing at the client and answers `code` from then on: the stream is over as far
        // as this handle is concerned, and there is nobody left to send a reset to.
        ErrorCode forget(ErrorCode code) noexcept {
            client_ = nullptr;
            stream_id_ = 0;
            alive_.reset();
            owner_lost_ = true;
            return code;
        }

        // What a handle answers once it has stopped pointing at a client: the error that stopped
        // it, or INVALID_ARGUMENT when it was spent by a finished call rather than by an owner that
        // went away. Two different things happened, so two different answers.
        ErrorCode spent() const noexcept {
            return owner_lost_ ? ErrorCode::CONNECTION_CLOSED : ErrorCode::INVALID_ARGUMENT;
        }

        Client* client_ = nullptr;
        std::uint32_t stream_id_ = 0;
        std::shared_ptr<std::atomic<bool>> alive_;
        bool owner_lost_ = false;
    };

    using Clock = std::chrono::steady_clock;

    explicit Client(ClientOptions options = {}) : options_(std::move(options)) {}

    ~Client() override {
        *alive_ = false;
        close();
    }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // Serves the connection over TLS. The context's options should list `h2` in `alpn`, and a
    // server behind a mux only speaks HTTP/2 to a client that named it.
    void use_tls(std::shared_ptr<tls::Context> context) { tls_context_ = std::move(context); }

    // Serves the connection over the [tls] section this client carries. Asked per connection, so a
    // reload reaches the next dial; setting it next to `use_tls` is refused at connect().
    void set_tls(tinyrpc::tls::Assembly assembly) {
        close();
        tls_ = std::move(assembly);
    }

    // Dials and completes the preface exchange: our SETTINGS out, the peer's SETTINGS in and
    // acknowledged. A connection that gets this far can be called on.
    //
    // The socket is not this object's. A loop this client starts here owns the resolve, the dial,
    // the handshake, every read and every write; this call waits on the client's mailbox instead
    // of in `poll()`. The name, the dial and the preface share one budget between them, and the
    // preface goes out on the loop at the only moment it may: connection up, nothing written.
    Expected<void> connect(std::string_view ip, std::uint16_t port) {
        close();
        const auto address = make_socket_address(ip, port);
        if (!address.has_value()) {
            return ErrorCode::ADDRESS_INVALID;
        }
        (void)address;
        // A wiring mistake is answered here, before a socket exists, exactly as the blocking
        // client answered it: the loop wires the same two sources again when it dials.
        const auto wired = resolve_tls(tls_, custom_layer(), tls::Endpoint::connect(ip));
        if (!wired) {
            return wired.error();
        }
        authority_ = bracketed_host(ip);
        authority_ += ':';
        authority_ += std::to_string(port);

        auto& owner = static_cast<net::internal::EndpointOwner&>(*this);
        endpoint_ = std::make_unique<net::internal::ClientEndpoint>(owner, resolver_,
                                                                    std::string(ip), port);
        const Expected<void> opened =
            endpoint_->open(tls_, custom_layer(), options_.connect_timeout_ms);
        if (!opened) {
            close();
            return opened.error();
        }
        const std::uint64_t attempt = endpoint_->attempt();
        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.request_timeout_ms);
        std::uint64_t seen = mailbox_seq();
        for (;;) {
            ErrorCode failure = ErrorCode::OK;
            {
                std::lock_guard<std::mutex> guard(mailbox_mutex_);
                if (peer_ready_) {
                    return make_ok();
                }
                failure = connect_error_;
            }
            if (failure != ErrorCode::OK) {
                close();
                return failure;
            }
            if (endpoint_->failed_attempt() == attempt) {
                // This client answers a dial it could not complete the same way, refused or not:
                // a caller holding an h2 connection has nothing to do with the difference. The
                // one case it does distinguish is a budget that ran out, which is not a peer that
                // said no.
                const ErrorCode reason = endpoint_->close_reason();
                close();
                return reason == ErrorCode::CONNECTION_TIMEOUT ? reason
                                                               : ErrorCode::HTTP_CONNECTION_REFUSED;
            }
            if (!wait_mailbox(seen, deadline)) {
                close();
                return ErrorCode::CONNECTION_TIMEOUT;
            }
            seen = mailbox_seq();
        }
    }

    // One unary call. `path` is the gRPC method path, `/package.Service/Method`, and `message`
    // is the payload without the five byte prefix. `timeout_ms` is the budget for this call; zero
    // means the one the connection was configured with, and either way it is what `grpc-timeout`
    // tells the peer -- a deadline the far end can stop working towards.
    //
    // The four verbs a caller with a stream of its own drives, in one line: open, write, end,
    // read. There is no second path through this client for a call that happens to fit in one
    // message.
    Expected<CallResult> unary(std::string_view path, BufferView message,
                               std::uint32_t timeout_ms = 0,
                               const std::vector<HeaderField>& extra_headers = {}) {
        if (!callable()) {
            return unavailable();
        }
        // Framed before a stream is spent on it: a message this client will not send is not a
        // reason to open one and write its head.
        const Expected<std::string> framed = encode_request_message(message);
        if (!framed) {
            return framed.error();
        }
        Expected<StreamHandle> opened = open_stream(path, extra_headers, timeout_ms);
        if (!opened) {
            // A ceiling the peer set, a head too large for its frame size, a stream that is
            // already gone: each is this call's failure and none of them leaves a partly written
            // frame behind. Anything else means the connection cannot be relied on afterwards.
            if (!local_failure(opened.error())) {
                close();
            }
            return opened.error();
        }
        StreamHandle stream = std::move(opened.value());
        const Expected<void> body = write_all(stream.id(), framed.value());
        if (!body) {
            // The same split as above: a stream the peer reset while the body was going out is
            // this call's answer having been decided, not a reason to take the connection away
            // from the streams it still carries.
            if (!local_failure(body.error())) {
                close();
            }
            return body.error();
        }
        return stream.recv();
    }

    // Waits for one stream's answer and decodes it. The wait is on the mailbox: the loop reads
    // the frames and leaves the finished record here, and this collects it -- which is also what
    // closes the stream, since an id below `next_stream_id_` with no record is one this client is
    // finished with.
    Expected<CallResult> receive_stream(std::uint32_t stream_id) {
        const Clock::time_point deadline = stream_deadline(stream_id);
        Outcome answer;
        std::uint64_t seen = mailbox_seq();
        for (;;) {
            ErrorCode failure = ErrorCode::OK;
            bool collected = false;
            {
                std::lock_guard<std::mutex> guard(mailbox_mutex_);
                const auto found = finished_.find(stream_id);
                if (found != finished_.end()) {
                    answer = std::move(found->second);
                    finished_.erase(found);
                    deadlines_.erase(stream_id);
                    collected = true;
                } else {
                    failure = connect_error_;
                }
            }
            if (collected) {
                // Taken here, closed there: the table belongs to the loop, so the record goes on
                // the loop rather than under the caller's hand.
                (void)post_task([this, stream_id]() { forget_on_loop(stream_id); });
                break;
            }
            if (failure != ErrorCode::OK) {
                close();
                return failure;
            }
            if (!wait_mailbox(seen, deadline)) {
                // Out of budget: the stream is given up and the connection with it, which is what
                // the blocking client did when its read ran out of time.
                close();
                return ErrorCode::CONNECTION_TIMEOUT;
            }
            seen = mailbox_seq();
        }
        if (answer.send_error != ErrorCode::OK) {
            return answer.send_error;
        }
        if (answer.reply.status != GrpcStatus::Ok) {
            return std::move(answer.reply);
        }
        if (answer.body.empty()) {
            // A Trailers-Only reply that says OK: nothing to parse, and nothing missing either.
            return std::move(answer.reply);
        }
        const auto length = peek_grpc_length(BufferView(answer.body));
        if (!length.has_value()) {
            return length.error();
        }
        if (length.value() > options_.max_message_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        if (answer.body.size() < GRPC_PREFIX_SIZE + length.value()) {
            return ErrorCode::GRPC_INVALID_MESSAGE;
        }
        if (answer.body.size() != GRPC_PREFIX_SIZE + length.value()) {
            // The peer's answer carries more than one message. One is the shape this client reads,
            // and returning the first with the rest dropped would be a truncation nobody could see.
            return ErrorCode::NOT_SUPPORTED;
        }
        if (!::tinyrpc::http2::valid_grpc_flag(static_cast<std::uint8_t>(answer.body[0]))) {
            // 0 and 1 are the only two values the prefix defines. A third one is a malformed
            // message, not a compression marker: reading it as "compressed" would send the bytes
            // looking for a decoder under an encoding the peer never named.
            return ErrorCode::GRPC_INVALID_MESSAGE;
        }
        if (answer.body[0] == '\x01') {
            // The peer compressed. Only a name this client advertised may arrive here -- anything
            // else would hand back compressed bytes under a plain name, which is worse than
            // failing, because the caller has no way to notice.
            const codec::Compressor* decoder = nullptr;
            for (const AcceptedEncoding& encoding : options_.accept_encodings) {
                if (::tinyrpc::http2::internal::ascii_equal_folded(encoding.name,
                                                                   answer.encoding)) {
                    decoder = encoding.compressor.get();
                    break;
                }
            }
            if (decoder == nullptr) {
                return ErrorCode::GRPC_INVALID_MESSAGE;
            }
            Buffer plain;
            const Expected<void> decoded = decoder->decompress(
                BufferView(answer.body).subview(GRPC_PREFIX_SIZE, length.value()),
                options_.max_message_size, plain);
            if (!decoded) {
                return decoded.error();
            }
            answer.reply.message = plain.to_string();
            return std::move(answer.reply);
        }
        answer.reply.message = answer.body.substr(GRPC_PREFIX_SIZE, length.value());
        return std::move(answer.reply);
    }

    // Opens a stream and writes its head. What the handle does with the stream -- its body, its
    // answer -- comes with the streaming paths; what is fixed here is who owns the id and when
    // opening is refused.
    Expected<StreamHandle> open_stream(std::string_view path,
                                       const std::vector<HeaderField>& extra_headers = {},
                                       std::uint32_t timeout_ms = 0) {
        if (!callable()) {
            return unavailable();
        }
        // A budget of zero means the one this connection was configured with. Either way it is
        // written as the header the peer reads *and* kept as the local deadline, so the two
        // numbers are never different and the far end never works towards a moment this client
        // has already stopped waiting at.
        const std::uint32_t budget_ms = timeout_ms == 0 ? options_.request_timeout_ms : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget_ms);
        auto op = std::make_shared<Op>();
        if (!post_task([this, headers = request_headers(path, extra_headers, budget_ms),
                        op]() mutable { open_on_loop(std::move(headers), op); })) {
            return unavailable();
        }
        if (!wait_op(op, deadline)) {
            close();
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (op->error != ErrorCode::OK) {
            return op->error;
        }
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            deadlines_[op->stream_id] = deadline;
        }
        return StreamHandle(this, op->stream_id, alive_);
    }

    // One gRPC message as it goes on the wire: the five byte prefix and the bytes it counts. This
    // is the verb a caller filling a stream by hand needs between `StreamHandle::send` and its own
    // payload -- the frames are this client's business, not the caller's.
    //
    // Compressed before it is framed, so the prefix carries the flag the peer reads before it
    // decides how to decode. A payload the compressor refuses is a local failure and never reaches
    // the wire.
    //
    // An empty message is sent as it is, not compressed: gRPC allows a request whose message is
    // zero bytes, every compressor in this tree refuses an empty input, and a block carrying
    // nothing but the coding's own header can only grow it. The prefix flag, not the header,
    // is what a peer reads per message, so an uncompressed empty message under a `grpc-encoding`
    // this client did advertise is exactly the case that flag exists for.
    Expected<std::string> encode_request_message(BufferView message) {
        if (message.size() > options_.max_message_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        if (options_.request_compressor == nullptr || options_.request_encoding.empty() ||
            message.empty()) {
            return encode_grpc_message(message, false);
        }
        Buffer squeezed;
        const Expected<void> squeezed_ok = options_.request_compressor->compress(message, squeezed);
        if (!squeezed_ok) {
            return squeezed_ok.error();
        }
        return encode_grpc_message(squeezed.view(), true);
    }

    // The largest message this client will send or accept, as configured.
    std::size_t max_message_size() const noexcept { return options_.max_message_size; }

    void close() noexcept {
        // Order matters. The loop reads `endpoint_` while it runs, so the pointer is cleared only
        // after the thread behind it is gone: release what the loop owns, end the loop, join it,
        // then reset. Resetting first would store null into a pointer the loop thread is reading
        // at that moment, and the reader would go on to use an endpoint whose last reference is
        // already being destroyed. A close reported from the loop itself cannot join its own
        // thread, so that caller leaves the endpoint in place for its owner to destroy.
        tearing_down_.store(true, std::memory_order_release);
        if (endpoint_ != nullptr) {
            endpoint_->close();
            if (endpoint_->stop()) {
                endpoint_.reset();
            }
        }
        tearing_down_.store(false, std::memory_order_release);
        incoming_.clear();
        streams_.clear();
        open_header_block_.reset();
        peer_ready_ = false;
        peer_ready_atomic_.store(false, std::memory_order_release);
        draining_ = false;
        draining_atomic_.store(false, std::memory_order_release);
        protocol_.clear();
        peer_ = ::tinyrpc::http2::internal::PeerSettings{};
        conn_send_window_ =
            static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
        next_stream_id_ = 1;
        last_answered_stream_ = 0;
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            connect_error_ = ErrorCode::OK;
            finished_.clear();
            deadlines_.clear();
            ++seq_;
        }
        mailbox_cv_.notify_all();
    }

    bool connected() const noexcept { return endpoint_ != nullptr; }

    // What ALPN settled on, empty on a plaintext connection. `h2` is the only answer a server
    // that also speaks HTTP/1 gives when the call is allowed through. Read on the loop, so the
    // copy is the caller's to keep.
    std::string negotiated_protocol() const {
        std::lock_guard<std::mutex> guard(mailbox_mutex_);
        return protocol_;
    }

private:
    // A control frame is small and has no deadline of its own: it is bounded by this so a peer
    // that stopped reading cannot hold the caller that is answering it.
    static constexpr std::uint32_t CONTROL_WRITE_TIMEOUT_MS = 1000;

    // One stream of this connection. A unary call owns one for its lifetime; what the pump needs
    // from it is the answer being assembled, and -- once the record is gone -- the fact that the
    // id is closed.
    struct Stream {
        std::uint32_t id = 0;
        // What may still go out on this stream, as the peer has granted it. The connection's own
        // credit is kept beside it, because both bounds apply and the smaller one wins.
        std::int64_t send_window =
            static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
        CallResult reply;
        std::string body;
        // The encoding the peer named for this body, empty when it sent the message as it is.
        std::string encoding;
        // This stream's header block while it is open, and how many fragments it has taken.
        std::string header_block;
        std::size_t header_fragments = 0;
        // The head block has been decoded; the next HEADERS on this stream is trailers.
        bool headers_seen = false;
        bool header_block_open = false;
        bool header_block_end_stream = false;
        // The answer is complete on the wire, whatever it says.
        bool finished = false;
        // A write that failed while the frame was being answered: kept on the stream so one
        // stream's write failure is not read as another's.
        ErrorCode send_error = ErrorCode::OK;
        // This end has written its END_STREAM, so nothing more may go out on this stream. The
        // peer may still be answering it.
        bool local_closed = false;
        // What this stream still owes the peer: the bytes the windows would not take yet, and the
        // frame that ends it once they have gone. The caller's budget lives beside the caller --
        // the loop spends no deadline of its own.
        std::string pending;
        std::size_t pending_offset = 0;
        bool ending = false;
        bool has_final = false;
        std::string final_frame;
    };

    static std::vector<Setting> client_settings() {
        // ENABLE_PUSH=0 because this client has nowhere to put a promised stream, and
        // INITIAL_WINDOW_SIZE at the protocol default so a server's first DATA frame is never
        // larger than a window this side actually keeps.
        return {
            {::tinyrpc::http2::internal::SETTING_ENABLE_PUSH, 0},
            {::tinyrpc::http2::internal::SETTING_INITIAL_WINDOW_SIZE,
             ::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE},
            {::tinyrpc::http2::internal::SETTING_MAX_FRAME_SIZE, HTTP2_MAX_FRAME_SIZE},
        };
    }

    // ---- the loop's side -----------------------------------------------------------------

    // Loop thread. A frame decided here leaves through the endpoint, which owns the ordering, the
    // backlog and the partial writes: every string handed over is whole, which is the property a
    // truncated write would break.
    Expected<void> send_frame(std::string bytes) {
        if (endpoint_ == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        return endpoint_->send(std::move(bytes));
    }

    // Loop thread, the endpoint's ready callback. The connection is up and not one application
    // byte has left, which is the only moment the preface may be queued and the only moment both
    // facts -- a protocol, and a wire nothing was written on -- hold at once.
    void on_endpoint_ready(net::internal::ClientEndpoint& endpoint) override {
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            protocol_ = std::string(endpoint.negotiated_protocol());
        }
        // Over TLS the handshake is the only point where both facts hold at once: the peer agreed
        // on a protocol, and not one application byte has left. A protocol this client does not
        // speak is answered here, instead of by the peer's frame parser -- and over TLS, so is
        // *no* protocol: RFC 9113 section 3.2 makes ALPN part of speaking h2 over `https`, so a
        // handshake that settled on nothing is a server that declined, not an h2c endpoint.
        // (A plaintext dial negotiates nothing by definition and must keep working.)
        if (!::tinyrpc::tls::alpn_permits_h2(protocol_) || (protocol_.empty() && tls_active())) {
            ::tinyrpc::tls::note_alpn_rejection(options_.metrics, ::tinyrpc::tls::AlpnRole::Client,
                                                protocol_);
            fail_connection(ErrorCode::TLS_ALPN_MISMATCH);
            return;
        }
        std::string greeting(::tinyrpc::http2::internal::CLIENT_PREFACE);
        greeting += ::tinyrpc::http2::internal::make_settings_frame(client_settings(), 0);
        const Expected<void> sent = send_frame(std::move(greeting));
        if (!sent) {
            fail_connection(sent.error());
            return;
        }
        // Not callable yet: the frame sizes and the window this client would spend are guesses
        // until the peer's SETTINGS arrives, and `handle_settings` is what says it did.
    }

    // Loop thread, the endpoint's readable callback: whatever the socket has, then every whole
    // frame in it.
    void on_endpoint_readable(net::internal::ClientEndpoint& endpoint) override {
        for (;;) {
            std::uint8_t chunk[16384];
            const IoResult got = endpoint.read(MutableBufferView(chunk, sizeof(chunk)));
            if (got.ok()) {
                if (got.bytes <= 0) {
                    return;
                }
                incoming_.append(chunk, static_cast<std::size_t>(got.bytes));
                const Expected<void> parsed = parse_incoming();
                if (!parsed) {
                    fail_connection(parsed.error());
                    return;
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
                // An h2 connection ends with GOAWAY and END_STREAM: a close that arrives first is
                // a truncated connection, which is how the blocking read loop read it too.
                fail_connection(ErrorCode::CONNECTION_CLOSED);
                return;
            }
            // Not a peer close and not a wait: the transport itself broke.
            fail_connection(ErrorCode::IO_ERROR);
            return;
        }
    }

    // Loop thread, once per tick. Every deadline in this client belongs to the caller waiting on
    // that stream, and the dial and handshake deadline belongs to `ClientConnection`, so nothing
    // is expired here.
    void on_endpoint_tick(net::internal::ClientEndpoint& endpoint, std::uint64_t now) override {
        (void)endpoint;
        (void)now;
    }

    void on_endpoint_closed(net::internal::ClientEndpoint& endpoint, ErrorCode reason) override {
        (void)endpoint;
        fail_connection(reason == ErrorCode::OK ? ErrorCode::CONNECTION_CLOSED : reason);
    }

    // Loop thread. The connection is over: every caller still waiting hears the same reason, and
    // the connection is retired so no later verb writes into it.
    void fail_connection(ErrorCode reason) {
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            if (connect_error_ == ErrorCode::OK) {
                connect_error_ = reason;
            }
            peer_ready_ = false;
            ++seq_;
        }
        peer_ready_atomic_.store(false, std::memory_order_release);
        mailbox_cv_.notify_all();
        if (endpoint_ != nullptr && !tearing_down_.load(std::memory_order_acquire)) {
            endpoint_->close();
        }
    }

    // Loop thread. Every whole frame in `incoming_` and nothing else: the bytes were read by the
    // callback above, so what is left here is the parser.
    Expected<void> parse_incoming() {
        for (;;) {
            const BufferView pending = incoming_.view();
            if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE) {
                return make_ok();
            }
            const auto parsed = ::tinyrpc::http2::internal::parse_frame_header(pending);
            if (!parsed.has_value()) {
                return ErrorCode::HTTP2_MALFORMED_FRAME;
            }
            const ::tinyrpc::http2::internal::FrameHeader frame = parsed.value();
            if (frame.length > peer_.max_frame_size) {
                return ErrorCode::HTTP2_MALFORMED_FRAME;
            }
            if (pending.size() < ::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length) {
                return make_ok();
            }
            const BufferView payload =
                pending.subview(::tinyrpc::http2::internal::FRAME_HEADER_SIZE, frame.length);
            const Expected<void> handled = handle_frame(frame, payload);
            incoming_.consume(::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length);
            if (!handled) {
                return handled.error();
            }
        }
    }

    // ---- one caller and the loop ---------------------------------------------------------

    // A verb that needs an answer rather than a notification -- an opening, a body being
    // scheduled, a cancel. The caller keeps it alive across the wait; the loop fills it in.
    struct Op {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        ErrorCode error = ErrorCode::OK;
        std::uint32_t stream_id = 0;
    };

    // The record a finished stream leaves for its caller: everything the loop decoded, handed
    // over whole so the decoding rules stay in one place.
    struct Outcome {
        CallResult reply;
        std::string body;
        std::string encoding;
        ErrorCode send_error = ErrorCode::OK;
    };

    std::uint64_t mailbox_seq() const {
        std::lock_guard<std::mutex> guard(mailbox_mutex_);
        return seq_;
    }

    void notify_mailbox() {
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            ++seq_;
        }
        mailbox_cv_.notify_all();
    }

    bool wait_mailbox(std::uint64_t seen, Clock::time_point deadline) {
        std::unique_lock<std::mutex> guard(mailbox_mutex_);
        return mailbox_cv_.wait_until(guard, deadline, [this, seen]() { return seq_ != seen; });
    }

    static bool wait_op(const std::shared_ptr<Op>& op, Clock::time_point deadline) {
        std::unique_lock<std::mutex> guard(op->mutex);
        return op->cv.wait_until(guard, deadline, [&op]() { return op->done; });
    }

    static void complete_op(const std::shared_ptr<Op>& op, ErrorCode error,
                            std::uint32_t stream_id = 0) {
        {
            std::lock_guard<std::mutex> guard(op->mutex);
            if (op->done) {
                return;
            }
            op->done = true;
            op->error = error;
            op->stream_id = stream_id;
        }
        op->cv.notify_all();
    }

    bool post_task(std::function<void()> task) {
        return endpoint_ != nullptr && endpoint_->run(std::move(task)).has_value();
    }

    // Whether a stream may be opened at all, from any thread: the connection is up and its
    // preface has been answered.
    bool callable() const {
        return endpoint_ != nullptr && peer_ready_atomic_.load(std::memory_order_acquire);
    }

    // Any thread. The reason this connection ended, `OK` while it has not: a caller that arrives
    // after the wire died reads why, instead of a bare CONNECTION_CLOSED that hides a protocol
    // error the peer's own frames produced.
    ErrorCode connection_error() const {
        std::lock_guard<std::mutex> guard(mailbox_mutex_);
        return connect_error_;
    }

    // What a verb answers when the connection cannot carry it: the recorded cause when there is
    // one, the plain "closed" when the loop simply is not there.
    ErrorCode unavailable() const {
        const ErrorCode recorded = connection_error();
        return recorded != ErrorCode::OK ? recorded : ErrorCode::CONNECTION_CLOSED;
    }

    // Any thread but the loop: the budget this stream was opened under. A stream whose opening
    // the caller has not recorded yet gets the connection's own budget, which is what it would
    // have had.
    Clock::time_point stream_deadline(std::uint32_t stream_id) const {
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            const auto found = deadlines_.find(stream_id);
            if (found != deadlines_.end()) {
                return found->second;
            }
        }
        return Clock::now() + std::chrono::milliseconds(options_.request_timeout_ms);
    }

    // ---- what the caller hands the loop -------------------------------------------------

    // Loop thread. What a write that found the wire already gone means to the caller: the
    // connection's own reason when it has one. The endpoint says "closed" for every retirement,
    // and the recorded cause is what tells a protocol error from a plain close.
    ErrorCode write_failure(ErrorCode code) const {
        return code == ErrorCode::CONNECTION_CLOSED ? unavailable() : code;
    }

    // Loop thread. Why a verb that found no stream to act on failed: the connection's own reason
    // when it has one -- the record is gone because the wire is -- and a bad argument only while
    // the connection is still up and the id simply is not one this client opened.
    ErrorCode no_stream_reason() const {
        const ErrorCode recorded = connection_error();
        return recorded != ErrorCode::OK ? recorded : ErrorCode::INVALID_ARGUMENT;
    }

    // Loop thread. Opens a stream and writes its head, then hands the id back.
    void open_on_loop(std::vector<std::pair<std::string, std::string>> headers,
                      const std::shared_ptr<Op>& op) {
        const Expected<std::uint32_t> opened = start_stream(headers);
        if (!opened) {
            // A peer still setting up is "closed" only for this call; once the wire itself is gone
            // that is the answer, not a bare "closed" that hides why.
            const ErrorCode reason = write_failure(opened.error());
            if (!local_failure(reason)) {
                fail_connection(reason);
            }
            complete_op(op, reason);
            return;
        }
        complete_op(op, ErrorCode::OK, opened.value());
    }

    // Loop thread. Takes body bytes for a stream and schedules them. What does not fit the
    // windows waits inside the stream for the peer's grant, so the caller is not held while a
    // peer that has stopped reading is not granting any.
    void queue_body_on_loop(std::uint32_t stream_id, std::string bytes, bool end_stream,
                            const std::shared_ptr<Op>& op) {
        Stream* stream = find_stream(stream_id);
        if (stream == nullptr || stream->local_closed || stream->ending) {
            // The stream went away under the write: its answer is already decided, and there is
            // nothing left to send it to. Why it went away is the caller's to hear.
            complete_op(op, no_stream_reason());
            return;
        }
        stream->pending.append(bytes);
        if (end_stream) {
            stream->ending = true;
        }
        const Expected<void> drained = drain_stream(stream_id);
        complete_op(op, drained ? ErrorCode::OK : drained.error());
    }

    // Loop thread. Ends a body: trailers as the second header block when the caller has any, an
    // empty DATA frame otherwise. The end is emitted after whatever the stream still owes, so the
    // frame ordering is the body's, not the caller's.
    void queue_end_on_loop(std::uint32_t stream_id, std::vector<HeaderField> trailers,
                           const std::shared_ptr<Op>& op) {
        Stream* stream = find_stream(stream_id);
        if (stream == nullptr || stream->local_closed || stream->ending) {
            complete_op(op, no_stream_reason());
            return;
        }
        std::vector<std::pair<std::string, std::string>> fields;
        for (const HeaderField& field : trailers) {
            // A pseudo header belongs to a head, not to trailers, and a field with no name is not
            // a field: both are dropped rather than written as something the peer must reject.
            if (field.name.empty() || field.name.front() == ':') {
                continue;
            }
            fields.emplace_back(field.name, field.value);
        }
        if (!fields.empty()) {
            const std::string block = encoder_.encode(fields);
            if (block.size() > peer_.max_frame_size) {
                complete_op(op, ErrorCode::LIMIT_EXCEEDED);
                return;
            }
            std::string frame;
            ::tinyrpc::http2::internal::append_frame(
                frame, ::tinyrpc::http2::internal::FrameType::Headers,
                ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                    ::tinyrpc::http2::internal::FLAG_END_STREAM,
                stream_id, block);
            stream->final_frame = std::move(frame);
            stream->has_final = true;
        }
        stream->ending = true;
        const Expected<void> drained = drain_stream(stream_id);
        complete_op(op, drained ? ErrorCode::OK : drained.error());
    }

    // Loop thread. Tells the peer to stop and closes the stream here. The record goes even when
    // the write fails: its caller has said it does not want the answer, so holding a slot for it
    // would only spend the ceiling on a stream nobody reads.
    void cancel_on_loop(std::uint32_t stream_id, const std::shared_ptr<Op>& op) {
        const auto found = streams_.find(stream_id);
        if (found == streams_.end()) {
            complete_op(op, no_stream_reason());
            return;
        }
        streams_.erase(found);
        if (endpoint_ == nullptr) {
            complete_op(op, ErrorCode::CONNECTION_CLOSED);
            return;
        }
        const Expected<void> sent = send_frame(::tinyrpc::http2::internal::make_rst_stream(
            stream_id, ::tinyrpc::http2::internal::FrameError::Cancel));
        complete_op(op, sent ? ErrorCode::OK : write_failure(sent.error()));
    }

    // Loop thread. A handle went away: the record goes now, because the slot is what another
    // stream is waiting for, and the reset goes out in order with everything else.
    void abandon_on_loop(std::uint32_t stream_id) {
        if (streams_.erase(stream_id) == 0 || endpoint_ == nullptr) {
            // The stream is already gone -- answered, cancelled, or reset by the peer -- so a
            // reset about it would be a frame the peer has to answer for nothing.
            return;
        }
        (void)send_frame(::tinyrpc::http2::internal::make_rst_stream(
            stream_id, ::tinyrpc::http2::internal::FrameError::Cancel));
    }

    // Loop thread. Writes whatever the peer's windows allow of what a stream still owes, and the
    // frame that ends it once nothing is left. Both credits are spent as the frames leave,
    // because both apply and the smaller one wins.
    Expected<void> drain_stream(std::uint32_t stream_id) {
        Stream* stream = find_stream(stream_id);
        if (stream == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        while (stream->pending_offset < stream->pending.size()) {
            const std::int64_t allowed =
                std::min<std::int64_t>({stream->send_window, conn_send_window_,
                                        static_cast<std::int64_t>(peer_.max_frame_size)});
            if (allowed <= 0) {
                // Nothing may go out until the peer grants window, and the grant arrives as a
                // frame: the scheduler resumes from the WINDOW_UPDATE that carries it.
                return make_ok();
            }
            const std::size_t length = static_cast<std::size_t>(std::min<std::int64_t>(
                allowed,
                static_cast<std::int64_t>(stream->pending.size() - stream->pending_offset)));
            std::string frame;
            ::tinyrpc::http2::internal::append_frame(
                frame, ::tinyrpc::http2::internal::FrameType::Data, 0, stream_id,
                std::string_view(stream->pending).substr(stream->pending_offset, length));
            const Expected<void> sent = send_frame(std::move(frame));
            if (!sent) {
                return write_failure(sent.error());
            }
            stream->pending_offset += length;
            stream->send_window -= static_cast<std::int64_t>(length);
            conn_send_window_ -= static_cast<std::int64_t>(length);
        }
        if (!stream->ending || stream->local_closed) {
            return make_ok();
        }
        // The frame that ends the stream carries the last of the bytes, and an empty body still
        // needs one frame to say so.
        std::string frame = stream->final_frame;
        if (!stream->has_final) {
            ::tinyrpc::http2::internal::append_frame(
                frame, ::tinyrpc::http2::internal::FrameType::Data,
                ::tinyrpc::http2::internal::FLAG_END_STREAM, stream_id, std::string_view{});
        }
        const Expected<void> sent = send_frame(std::move(frame));
        if (!sent) {
            return write_failure(sent.error());
        }
        stream->local_closed = true;
        return make_ok();
    }

    // Loop thread. Credit arrived, for one stream or for the connection: every stream that was
    // waiting on it is scheduled now. The ids are collected first, because a frame that fails to
    // land takes the connection down and the records with it.
    void drain_waiting_streams() {
        std::vector<std::uint32_t> waiting;
        waiting.reserve(streams_.size());
        for (const auto& entry : streams_) {
            if (entry.second.pending_offset < entry.second.pending.size() ||
                (entry.second.ending && !entry.second.local_closed)) {
                waiting.push_back(entry.first);
            }
        }
        for (const std::uint32_t stream_id : waiting) {
            const Expected<void> drained = drain_stream(stream_id);
            if (!drained) {
                fail_connection(drained.error());
                return;
            }
        }
    }

    // ---- the caller's verbs -------------------------------------------------------------

    // Part of a body its caller is still writing. Returns once the bytes are scheduled, not once
    // they are on the wire: what does not fit the windows goes out when the peer grants it.
    Expected<void> send_stream_data(std::uint32_t stream_id, BufferView bytes) {
        return schedule_body(stream_id, bytes.as_string_view(), false);
    }

    // Ends a body: trailers as the second header block when the caller has any, an empty DATA
    // frame otherwise. Trailers are the only place fields may follow a stream's data.
    Expected<void> send_stream_end(std::uint32_t stream_id,
                                   const std::vector<HeaderField>& trailers) {
        if (endpoint_ == nullptr) {
            return unavailable();
        }
        const Clock::time_point deadline = stream_deadline(stream_id);
        auto op = std::make_shared<Op>();
        if (!post_task([this, stream_id, carried = trailers, op]() mutable {
                queue_end_on_loop(stream_id, std::move(carried), op);
            })) {
            return unavailable();
        }
        if (!wait_op(op, deadline)) {
            close();
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (op->error != ErrorCode::OK) {
            if (!local_failure(op->error)) {
                close();
            }
            return op->error;
        }
        return make_ok();
    }

    // One whole message body, scheduled and ended in one hop: what a unary call writes.
    Expected<void> write_all(std::uint32_t stream_id, std::string_view body) {
        return schedule_body(stream_id, body, true);
    }

    Expected<void> schedule_body(std::uint32_t stream_id, std::string_view bytes, bool end) {
        if (endpoint_ == nullptr) {
            return unavailable();
        }
        const Clock::time_point deadline = stream_deadline(stream_id);
        auto op = std::make_shared<Op>();
        if (!post_task([this, stream_id, copy = std::string(bytes), end, op]() mutable {
                queue_body_on_loop(stream_id, std::move(copy), end, op);
            })) {
            return unavailable();
        }
        if (!wait_op(op, deadline)) {
            close();
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (op->error != ErrorCode::OK) {
            if (!local_failure(op->error)) {
                close();
            }
            return op->error;
        }
        return make_ok();
    }

    // Tells the peer to stop and closes the stream here: an answer already on the wire is
    // dropped, which is what cancelling means. A control frame is small and has no deadline of
    // its own, so it is bounded by the control budget rather than by the stream's.
    Expected<void> cancel_stream(std::uint32_t stream_id) {
        if (endpoint_ == nullptr) {
            return unavailable();
        }
        auto op = std::make_shared<Op>();
        if (!post_task([this, stream_id, op]() { cancel_on_loop(stream_id, op); })) {
            return unavailable();
        }
        if (!wait_op(op, Clock::now() + std::chrono::milliseconds(CONTROL_WRITE_TIMEOUT_MS))) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        // OK is the absence of an error rather than one to carry: an Expected built from it would
        // hold "failed with OK", which reads as neither.
        if (op->error != ErrorCode::OK) {
            return op->error;
        }
        return make_ok();
    }

    // The same reset for the path that cannot wait: handed to the loop and forgotten, because a
    // destructor is not a place to wake a thread, let alone to wait on a socket. The record goes
    // on the loop, in order with every frame, before the reset.
    void abandon_stream(std::uint32_t stream_id) noexcept {
        (void)post_task([this, stream_id]() { abandon_on_loop(stream_id); });
    }

    Expected<void> handle_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                BufferView payload) {
        if (open_header_block_.has_value() &&
            frame.type != ::tinyrpc::http2::internal::FrameType::Continuation) {
            // RFC 9113 section 6.2: a header block is CONTINUATION frames and nothing
            // else until END_HEADERS.
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        switch (frame.type) {
            case ::tinyrpc::http2::internal::FrameType::Settings:
                return handle_settings(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Ping:
                return handle_ping(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Headers:
                return handle_headers_frame(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Continuation:
                return handle_continuation_frame(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::Data:
                return handle_data(frame, payload);
            case ::tinyrpc::http2::internal::FrameType::WindowUpdate: {
                const auto increment = ::tinyrpc::http2::internal::parse_window_update(payload);
                if (!increment.has_value()) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                const auto delta = static_cast<std::int64_t>(increment.value());
                // A window may not grow past 2^31-1; a peer that pushes it there ends the
                // call, which is the bound the server keeps on its own windows.
                if (frame.stream_id == 0) {
                    if (!::tinyrpc::http2::internal::add_window(conn_send_window_, delta)) {
                        return ErrorCode::HTTP2_STREAM_ERROR;
                    }
                    drain_waiting_streams();
                    return make_ok();
                }
                Stream* stream = find_stream(frame.stream_id);
                if (stream == nullptr) {
                    if (frame.stream_id >= next_stream_id_) {
                        return ErrorCode::HTTP2_PROTOCOL_ERROR;
                    }
                    // Credit for a stream that is gone: the connection window above is still the
                    // one this call spends, so the frame is not this call's business.
                    return make_ok();
                }
                if (!::tinyrpc::http2::internal::add_window(stream->send_window, delta)) {
                    return ErrorCode::HTTP2_STREAM_ERROR;
                }
                drain_waiting_streams();
                return make_ok();
            }
            case ::tinyrpc::http2::internal::FrameType::RstStream: {
                const auto error = ::tinyrpc::http2::internal::parse_rst_stream(payload);
                if (!error.has_value()) {
                    return ErrorCode::HTTP2_MALFORMED_FRAME;
                }
                Stream* stream = find_stream(frame.stream_id);
                if (stream == nullptr) {
                    // A reset about a stream this client already closed says nothing about the
                    // ones still open, and an id it never opened is a protocol error.
                    if (frame.stream_id >= next_stream_id_) {
                        return ErrorCode::HTTP2_PROTOCOL_ERROR;
                    }
                    return make_ok();
                }
                stream->reply.status = GrpcStatus::Unavailable;
                stream->reply.status_message = "stream reset by the peer";
                if (error.value() == ::tinyrpc::http2::internal::FrameError::Cancel) {
                    stream->reply.status = GrpcStatus::Cancelled;
                }
                finish_stream(stream->id);
                return make_ok();
            }
            case ::tinyrpc::http2::internal::FrameType::GoAway: {
                if (frame.stream_id != 0) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                const auto announced = ::tinyrpc::http2::internal::parse_goaway(payload);
                if (!announced.has_value()) {
                    return announced.error();
                }
                // RFC 9113 section 6.8: a second GOAWAY may only lower the last stream id. One
                // that raises it is a peer saying two different things about what it will answer.
                if (draining_ && announced.value().last_stream_id > last_answered_stream_) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                draining_ = true;
                draining_atomic_.store(true, std::memory_order_release);
                last_answered_stream_ = announced.value().last_stream_id;
                // The streams the peer has just said it will not answer are over now, and saying
                // so here is what keeps their callers from waiting out a deadline for a frame
                // that is not coming. The ones at or below the line keep reading: those are the
                // answers the peer promised. The ids are collected first, because finishing a
                // stream takes its record out of the table this loop is walking.
                std::vector<std::uint32_t> refused;
                for (auto& entry : streams_) {
                    if (entry.first > last_answered_stream_ && !entry.second.finished) {
                        entry.second.reply.status = GrpcStatus::Unavailable;
                        entry.second.reply.status_message =
                            "the peer is going away and will not answer this stream";
                        refused.push_back(entry.first);
                    }
                }
                for (const std::uint32_t stream_id : refused) {
                    finish_stream(stream_id);
                }
                return make_ok();
            }
            case ::tinyrpc::http2::internal::FrameType::PushPromise:
                // A promise to a client that advertised ENABLE_PUSH=0 is a protocol error, and
                // this client has nowhere to receive one anyway.
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            default:
                // PRIORITY, and anything the peer invented: ignored, as the protocol asks.
                return make_ok();
        }
    }

    Expected<void> handle_settings(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                   BufferView payload) {
        if (frame.stream_id != 0) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return payload.empty() ? make_ok() : ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const std::uint32_t previous_initial = peer_.initial_window_size;
        const Expected<void> applied = ::tinyrpc::http2::internal::apply_settings(payload, peer_);
        if (!applied) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        // RFC 9113 section 6.5.2: a new INITIAL_WINDOW_SIZE changes every open stream's send
        // window by the difference between the two values, not to the new value. Applying it to
        // new streams only would leave a call that is already running on the old bound.
        if (peer_.initial_window_size != previous_initial) {
            const auto delta = static_cast<std::int64_t>(peer_.initial_window_size) -
                               static_cast<std::int64_t>(previous_initial);
            for (auto& entry : streams_) {
                if (!::tinyrpc::http2::internal::add_window(entry.second.send_window, delta)) {
                    return ErrorCode::HTTP2_STREAM_ERROR;
                }
            }
            drain_waiting_streams();
        }
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            peer_ready_ = true;
            ++seq_;
        }
        peer_ready_atomic_.store(true, std::memory_order_release);
        mailbox_cv_.notify_all();
        const std::string ack = ::tinyrpc::http2::internal::make_settings_ack();
        return send_frame(ack);
    }

    Expected<void> handle_ping(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload) {
        if (payload.size() != 8) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return make_ok();
        }
        std::array<std::uint8_t, 8> echoed{};
        std::memcpy(echoed.data(), payload.data(), echoed.size());
        const std::string ack = ::tinyrpc::http2::internal::make_ping(true, echoed);
        return send_frame(ack);
    }

    // A HEADERS frame that opens a response header block. Splitting the block across
    // CONTINUATION frames is the sender's choice, so the fragments are collected on the stream
    // they belong to and decoded once END_HEADERS arrives, as the server does for a request.
    Expected<void> handle_headers_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                        BufferView payload) {
        Stream* stream = find_stream(frame.stream_id);
        if (stream == nullptr) {
            // A block about a stream this client is finished with describes nothing it can use.
            // An id it never opened is a protocol error, which is the line frame ids draw: 0 is
            // the connection, and anything at or above the next id was never opened here.
            if (frame.stream_id == 0 || frame.stream_id >= next_stream_id_) {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            return refuse_closed_stream(frame);
        }
        if (open_header_block_.has_value() || stream->header_block_open) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        open_header_block_ = frame.stream_id;
        stream->header_block_open = true;
        stream->header_block.clear();
        stream->header_fragments = 0;
        stream->header_block_end_stream = ::tinyrpc::http2::internal::has_flag(
            frame, ::tinyrpc::http2::internal::FLAG_END_STREAM);
        return collect_header_fragment(*stream, frame, payload);
    }

    // A CONTINUATION frame belongs to the stream that opened the block, and to no other.
    Expected<void> handle_continuation_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                             BufferView payload) {
        if (!open_header_block_.has_value() || open_header_block_.value() != frame.stream_id) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        Stream* stream = find_stream(frame.stream_id);
        if (stream == nullptr) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        return collect_header_fragment(*stream, frame, payload);
    }

    // Appends one fragment to the stream's open block and decodes the whole block on
    // END_HEADERS. The accumulator is per stream, so a block about one stream can be assembled
    // while another stream's DATA is in flight; that a block is open at all stays connection
    // wide, because HPACK decoding is ordered.
    Expected<void> collect_header_fragment(Stream& stream,
                                           const ::tinyrpc::http2::internal::FrameHeader& frame,
                                           BufferView payload) {
        const auto fragment = ::tinyrpc::http2::internal::header_fragment(frame, payload);
        if (!fragment.has_value()) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const BufferView bytes = fragment.value().bytes;
        stream.header_block.append(bytes.as_string_view());
        if (++stream.header_fragments > HTTP2_MAX_CONTINUATION_COUNT) {
            // The bound the server holds a request to as well: a reply that needs more
            // fragments is streaming a header set, not describing a response.
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (!::tinyrpc::http2::internal::has_flag(frame,
                                                  ::tinyrpc::http2::internal::FLAG_END_HEADERS)) {
            return make_ok();
        }
        open_header_block_.reset();
        stream.header_block_open = false;
        const auto decoded = decoder_.decode(BufferView(stream.header_block));
        if (!decoded.has_value()) {
            return ErrorCode::HTTP2_COMPRESSION_ERROR;
        }
        // The first block on a stream is the response head and has to carry `:status`; a block
        // after it is trailers, which by definition carries only regular fields. Treating the
        // two alike is how a client ends up reading `grpc-status` from a head block that refused
        // the call.
        const bool head_block = !stream.headers_seen;
        stream.headers_seen = true;
        bool saw_status = false;
        for (const HeaderField& field : decoded.value()) {
            if (field.name == ":status") {
                if (!head_block) {
                    return ErrorCode::HTTP2_PROTOCOL_ERROR;
                }
                saw_status = true;
                if (field.value != "200") {
                    stream.reply.status = GrpcStatus::Internal;
                    stream.reply.status_message = std::string("HTTP status ") + field.value;
                }
                continue;
            }
            if (field.name == "grpc-encoding") {
                // Carried on the head block, because that is where a peer says how it encoded
                // the body it is about to send. A trailer naming it describes nothing this call
                // can still act on.
                if (head_block) {
                    stream.encoding = field.value;
                }
                continue;
            }
            if (field.name == "grpc-status") {
                stream.reply.status = status_from_text(field.value);
                continue;
            }
            if (field.name == "grpc-message") {
                stream.reply.status_message = decode_grpc_message_text(field.value);
                continue;
            }
            if (field.name == "grpc-status-details-bin") {
                // A `-bin` trailer is base64 so that a protobuf message can travel in a header.
                // A value that does not decode is not a detail this call can be described by,
                // and answering the call as if the trailer were absent would hide a peer that is
                // misencoding from the one place that would notice.
                const auto decoded = base64_decode(field.value, GRPC_STATUS_DETAILS_MAX_BYTES);
                if (!decoded.has_value()) {
                    return decoded.error();
                }
                const auto parsed = parse_grpc_status_details(decoded.value().view());
                if (!parsed.has_value()) {
                    return parsed.error();
                }
                stream.reply.status_details = parsed.value();
                // Kept in the raw trailer list as well: a caller with its own protobuf runtime
                // reads the same bytes this layer just read, and nothing here is the only copy.
                stream.reply.trailers.emplace_back(field.name, field.value);
                continue;
            }
            if (::tinyrpc::http2::internal::is_pseudo_header(field.name)) {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            if (head_block) {
                continue;  // content-type and the like describe the body, not the call
            }
            stream.reply.trailers.emplace_back(field.name, field.value);
        }
        if (head_block && !saw_status) {
            return ErrorCode::HTTP2_PROTOCOL_ERROR;
        }
        if (stream.header_block_end_stream) {
            finish_stream(stream.id);
        }
        return make_ok();
    }

    Expected<void> handle_data(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload) {
        Stream* stream = find_stream(frame.stream_id);
        if (stream == nullptr || stream->finished) {
            // Data about a stream this client is finished with: the answer it belongs to has
            // already been handed over, and the connection underneath is not what is at fault.
            // An id never opened, or the connection itself, is a protocol error.
            if (frame.stream_id == 0 || frame.stream_id >= next_stream_id_) {
                return ErrorCode::HTTP2_PROTOCOL_ERROR;
            }
            // The bytes were still counted against the connection's window when they arrived, and
            // giving that credit back is what keeps a peer from stalling on data that was thrown
            // away here.
            const Expected<void> credited = return_connection_credit(payload.size());
            if (!credited) {
                return credited.error();
            }
            return refuse_closed_stream(frame);
        }
        // Padding counts against flow control but is not part of the message.
        const auto stripped = ::tinyrpc::http2::internal::data_payload(frame, payload);
        if (!stripped.has_value()) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        const BufferView body = stripped.value().data;
        if (body.empty()) {
            if (::tinyrpc::http2::internal::has_flag(frame,
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
                finish_stream(stream->id);
            }
            return make_ok();
        }
        if (stream->body.size() + body.size() > options_.max_message_size + GRPC_PREFIX_SIZE) {
            // The declared length is checked again after the stream ends; this is the bound that
            // keeps a peer from filling memory before it gets there. The frame that crossed it is
            // still credited back to the connection, for the same reason as above.
            stream->send_error = ErrorCode::LIMIT_EXCEEDED;
            finish_stream(stream->id);
            return return_connection_credit(payload.size());
        }
        stream->body.append(body.as_string_view());
        // Return the window at once: this client hands every byte to the caller's message, so
        // there is nothing it could hold back.
        std::string credit;
        credit += ::tinyrpc::http2::internal::make_window_update(
            frame.stream_id, static_cast<std::uint32_t>(payload.size()));
        credit += ::tinyrpc::http2::internal::make_window_update(
            0, static_cast<std::uint32_t>(payload.size()));
        const Expected<void> sent = send_frame(std::move(credit));
        if (!sent) {
            // One stream's write failure is that stream's verdict, not another's.
            stream->send_error = sent.error();
        }
        if (::tinyrpc::http2::internal::has_flag(frame,
                                                 ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
            finish_stream(stream->id);
        }
        return make_ok();
    }

    Stream* find_stream(std::uint32_t stream_id) {
        const auto found = streams_.find(stream_id);
        return found == streams_.end() ? nullptr : &found->second;
    }

    // Claims the next client id and registers its record before the request is written: a frame
    // that arrives while the request is still going out has to land somewhere.
    std::uint32_t open_stream_record() {
        const std::uint32_t stream_id = next_stream_id_;
        next_stream_id_ += 2U;
        Stream fresh;
        fresh.id = stream_id;
        fresh.send_window = static_cast<std::int64_t>(peer_.initial_window_size);
        streams_.emplace(stream_id, std::move(fresh));
        return stream_id;
    }

    // Loop thread. The answer is complete: the record leaves the table -- which is also what
    // closes the id, since an id below `next_stream_id_` with no record is one this client is
    // finished with -- and the caller waiting for it finds the whole thing in the mailbox.
    void finish_stream(std::uint32_t stream_id) {
        Stream* stream = find_stream(stream_id);
        if (stream == nullptr || stream->finished) {
            return;
        }
        stream->finished = true;
        Outcome outcome;
        outcome.reply = std::move(stream->reply);
        outcome.body = std::move(stream->body);
        outcome.encoding = std::move(stream->encoding);
        outcome.send_error = stream->send_error;
        {
            std::lock_guard<std::mutex> guard(mailbox_mutex_);
            finished_[stream_id] = std::move(outcome);
            ++seq_;
        }
        mailbox_cv_.notify_all();
        // The record stays in the table until its caller collects the answer: the id is closed by
        // the collection, not by the frame that completed it. Dropping it here would make a peer
        // that answers early look like a stream that never existed, and a caller still writing its
        // body would be told its own stream had gone.
    }

    // Loop thread. The caller has the answer: the record goes now, which is what closes the id.
    void forget_on_loop(std::uint32_t stream_id) { streams_.erase(stream_id); }

    // The connection survives these: this end refused the work, or the stream it was for is
    // already gone, and either way nothing was written that the peer has to be told about. A peer
    // that is draining refuses new streams for the same reason: what it will answer is still
    // worth reading, so the connection stays open until those answers are in.
    bool local_failure(ErrorCode code) const noexcept {
        return code == ErrorCode::RESOURCE_EXHAUSTED || code == ErrorCode::LIMIT_EXCEEDED ||
               code == ErrorCode::INVALID_ARGUMENT ||
               (code == ErrorCode::CONNECTION_CLOSED &&
                draining_atomic_.load(std::memory_order_acquire));
    }

    // RFC 9113 section 6.9: bytes that arrived against the connection's window are accounted for
    // even when the stream they came on is not one this client will read.
    Expected<void> return_connection_credit(std::size_t bytes) {
        if (bytes == 0) {
            return make_ok();
        }
        const std::string update =
            ::tinyrpc::http2::internal::make_window_update(0, static_cast<std::uint32_t>(bytes));
        return send_frame(update);
    }

    // RFC 9113 section 5.1: a frame about a stream this client has closed is a stream error about
    // a stream that is gone, not a reason to drop a connection other streams may be using --
    // which is what the single stream client had to do, having nowhere else to put the frame.
    Expected<void> refuse_closed_stream(const ::tinyrpc::http2::internal::FrameHeader& frame) {
        const std::string reset = ::tinyrpc::http2::internal::make_rst_stream(
            frame.stream_id, ::tinyrpc::http2::internal::FrameError::StreamClosed);
        return send_frame(reset);
    }

    // Writes the request head and hands back the id: the one place a stream starts, so the
    // ceiling the peer set is judged where every opening goes through it.
    Expected<std::uint32_t> start_stream(
        const std::vector<std::pair<std::string, std::string>>& headers) {
        if (endpoint_ == nullptr || !peer_ready_) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        // After GOAWAY the peer will not answer a stream it has not seen, so opening one spends an
        // id and a round trip to learn what the last frame already said.
        if (draining_) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        // RFC 9113 section 6.5.2: MAX_CONCURRENT_STREAMS is a ceiling the peer will enforce by
        // resetting the excess, so opening past it spends a round trip and a reset to learn what
        // the peer already said. Refused here, before an id is claimed.
        if (streams_.size() >= static_cast<std::size_t>(peer_.max_concurrent_streams)) {
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        // One HEADERS frame carries the block, as the server's own heads and trailers do. A block
        // the peer's frame size cannot hold would be a frame it has to reject, so the caller hears
        // about it before an id is claimed.
        const std::string block = encoder_.encode(headers);
        if (block.size() > peer_.max_frame_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const std::uint32_t stream_id = open_stream_record();
        std::string wire;
        ::tinyrpc::http2::internal::append_frame(
            wire, ::tinyrpc::http2::internal::FrameType::Headers,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream_id, block);
        const Expected<void> sent = send_frame(std::move(wire));
        if (!sent) {
            streams_.erase(stream_id);
            return sent.error();
        }
        return stream_id;
    }

    // The request head as gRPC writes it. `grpc-timeout` is always written: every stream in this
    // client is spent a deadline, and the peer is told the one that will actually be enforced.
    std::vector<std::pair<std::string, std::string>> request_headers(
        std::string_view path, const std::vector<HeaderField>& extra_headers,
        std::uint32_t budget_ms) {
        std::vector<std::pair<std::string, std::string>> headers{
            {":method", "POST"},
            {":scheme", tls_active() ? "https" : "http"},
            {":path", std::string(path)},
            {":authority", authority_},
            {"content-type", std::string(GRPC_CONTENT_TYPE)},
            {"te", "trailers"},
        };
        headers.emplace_back("grpc-timeout",
                             ::tinyrpc::http2::internal::format_grpc_timeout(budget_ms));
        if (!options_.accept_encodings.empty()) {
            std::string advertising;
            for (const AcceptedEncoding& encoding : options_.accept_encodings) {
                if (!advertising.empty()) {
                    advertising.push_back(',');
                }
                advertising.append(encoding.name);
            }
            headers.emplace_back("grpc-accept-encoding", std::move(advertising));
        }
        if (options_.request_compressor != nullptr && !options_.request_encoding.empty()) {
            headers.emplace_back("grpc-encoding", options_.request_encoding);
        }
        for (const HeaderField& field : extra_headers) {
            if (field.name.empty() || field.name.front() == ':') {
                continue;
            }
            bool taken = false;
            for (const auto& written : headers) {
                if (written.first == field.name) {
                    taken = true;
                    break;
                }
            }
            if (taken) {
                continue;
            }
            headers.emplace_back(field.name, field.value);
        }
        return headers;
    }

    static GrpcStatus status_from_text(std::string_view text) noexcept {
        std::uint32_t value = 0;
        if (text.empty() || text.size() > 3) {
            return GrpcStatus::Unknown;
        }
        for (const char character : text) {
            if (character < '0' || character > '9') {
                return GrpcStatus::Unknown;
            }
            value = value * 10U + static_cast<std::uint32_t>(character - '0');
        }
        if (value > static_cast<std::uint32_t>(GrpcStatus::Unauthenticated)) {
            return GrpcStatus::Unknown;
        }
        return static_cast<GrpcStatus>(value);
    }

    ClientOptions options_;
    std::shared_ptr<tls::Context> tls_context_;
    // The [tls] section as handed over. At most one of it and `tls_context_` governs a dial.
    tinyrpc::tls::Assembly tls_;

    // Whether the call in flight is encrypted: `:scheme` and the ALPN expectation both follow it.
    bool tls_active() const noexcept { return tls_.enabled() || tls_context_ != nullptr; }

    // The context handed over directly, in the shape `resolve_tls` takes it.
    tls::Custom custom_layer() const {
        return tls_context_ != nullptr ? tls::Custom::from_context(tls_context_) : tls::Custom{};
    }
    // The loop this client dials through, the resolver it dials with, and the mailbox that
    // carries the loop's answers back to the callers.
    Resolver resolver_;
    std::unique_ptr<net::internal::ClientEndpoint> endpoint_;
    mutable std::mutex mailbox_mutex_;
    std::condition_variable mailbox_cv_;
    std::uint64_t seq_ = 0;
    ErrorCode connect_error_ = ErrorCode::OK;
    // Finished streams, by id, and the budget each open stream was given. Written by the loop and
    // read by the caller under `mailbox_mutex_`.
    std::unordered_map<std::uint32_t, Outcome> finished_;
    std::unordered_map<std::uint32_t, Clock::time_point> deadlines_;
    // The two facts a caller cannot read out of loop-owned state: whether a stream may be opened,
    // and whether the peer is draining.
    std::atomic<bool> peer_ready_atomic_{false};
    std::atomic<bool> draining_atomic_{false};
    // Shared with every handle this client hands out, and cleared before close() runs in the
    // destructor: a handle is move only but the client need not outlive it, so this is what tells
    // a handle that its owner is gone.
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    // Set while close() is destroying the endpoint, so a teardown reported from inside that
    // destruction is not answered on the object being destroyed.
    std::atomic<bool> tearing_down_{false};
    Buffer incoming_;
    ::tinyrpc::http2::internal::HpackEncoder encoder_;
    ::tinyrpc::http2::internal::HpackDecoder decoder_;
    ::tinyrpc::http2::internal::PeerSettings peer_;
    // The streams this connection is carrying, by id. The pump finds the record a frame belongs
    // to here, so a frame about one stream never has to be read as "the" stream's.
    std::unordered_map<std::uint32_t, Stream> streams_;
    // The id of the stream whose header block is open, empty when none is. Connection wide
    // because HPACK decoding is ordered: a block is CONTINUATION frames and nothing else until
    // END_HEADERS, even though the fragments accumulate on the stream they belong to.
    std::optional<std::uint32_t> open_header_block_;
    std::string authority_;
    std::string protocol_;
    std::int64_t conn_send_window_ =
        static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
    std::uint32_t next_stream_id_ = 1;
    // The peer's GOAWAY, kept for as long as this connection lives: it is the highest stream the
    // peer will still answer, and the reason a stream above it is over before its answer is.
    bool draining_ = false;
    std::uint32_t last_answered_stream_ = 0;
    // Loop thread: whether the peer's SETTINGS has arrived. Mirrored above for the callers.
    bool peer_ready_ = false;
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_CLIENT_HPP