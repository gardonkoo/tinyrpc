#ifndef TINYRPC_HTTP2_CLIENT_HPP
#define TINYRPC_HTTP2_CLIENT_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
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
#include "tinyrpc/net/internal/transport_status.hpp"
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
// What it does not do is decide which thread drives that. There is no lock in here: every verb
// reads and writes this one connection, so one thread at a time has to be inside it. The contract
// is a single driver -- one thread per connection, or a pool that lends a connection to one caller
// at a time, which is what rpc::RpcClient does. Two threads inside the same Client is a data race,
// not a queue, and the way to run more calls than one connection can carry is more connections.
// Passing a connection between threads is fine as long as the pool's handover is the
// happens-before edge between them.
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

class Client {
public:
    // A handle to one stream: move only, one owner, driven from the thread that drives this
    // client. It carries the id and nothing else yet -- the body and the answer join it as the
    // streaming paths land -- but it is the thing that decides when a stream is released.
    class StreamHandle {
    public:
        StreamHandle() noexcept = default;
        StreamHandle(StreamHandle&& other) noexcept
            : client_(other.client_), stream_id_(other.stream_id_) {
            other.client_ = nullptr;
            other.stream_id_ = 0;
        }
        StreamHandle& operator=(StreamHandle&& other) noexcept {
            if (this != &other) {
                abandon();
                client_ = other.client_;
                stream_id_ = other.stream_id_;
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
                return ErrorCode::INVALID_ARGUMENT;
            }
            return client_->send_stream_data(stream_id_, data);
        }

        // Ends the request body, carrying trailers when the caller has any. After this the stream
        // is half closed here and only the answer is left.
        Expected<void> finish(const std::vector<HeaderField>& trailers = {}) {
            if (client_ == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            return client_->send_stream_end(stream_id_, trailers);
        }

        // Waits for the answer, reading this connection until the stream is complete. The stream
        // leaves the table with it, so nothing is left for the handle to abandon afterwards.
        Expected<CallResult> recv() {
            if (client_ == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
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
                return ErrorCode::INVALID_ARGUMENT;
            }
            Client* const client = client_;
            const std::uint32_t stream_id = stream_id_;
            client_ = nullptr;
            stream_id_ = 0;
            return client->cancel_stream(stream_id);
        }

    private:
        friend class Client;
        StreamHandle(Client* client, std::uint32_t stream_id) noexcept
            : client_(client), stream_id_(stream_id) {}

        // A stream whose handle went away is one nobody will read, so the peer is told so. The
        // reset is queued rather than written: a destructor is not a place to wait on a socket,
        // and a write that only partly lands would desync the connection.
        void abandon() noexcept {
            if (client_ != nullptr) {
                client_->abandon_stream(stream_id_);
                client_ = nullptr;
                stream_id_ = 0;
            }
        }

        Client* client_ = nullptr;
        std::uint32_t stream_id_ = 0;
    };

    using Clock = std::chrono::steady_clock;

    explicit Client(ClientOptions options = {}) : options_(std::move(options)) {}

    ~Client() { close(); }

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
    Expected<void> connect(std::string_view ip, std::uint16_t port) {
        close();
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
        const DialResult dial = dial_socket(fd, *address, options_.connect_timeout_ms);
        if (dial.status == DialResult::Status::TIMED_OUT) {
            return ErrorCode::CONNECTION_TIMEOUT;
        }
        if (dial.status == DialResult::Status::FAILED) {
            // This client answers a dial it could not complete the same way, refused or not: a
            // caller holding an h2 connection has nothing to do with the difference.
            return ErrorCode::HTTP_CONNECTION_REFUSED;
        }
        (void)set_socket_option(fd, IPPROTO_TCP, TCP_NODELAY, 1);

        // Where the record layer comes from: the [tls] section this client carries, or a context
        // handed over directly. Resolved before the preface is written, so a wiring mistake is an
        // error the caller reads instead of a frame the peer rejects.
        const auto wired = resolve_tls(tls_, custom_layer(), tls::Endpoint::connect(ip));
        if (!wired) {
            return wired.error();
        }
        if (wired.value() != nullptr) {
            transport_ = (*wired.value())(std::move(guard));
        } else {
            transport_ = std::make_unique<PlainTransport>(std::move(guard));
        }
        if (transport_ == nullptr || !is_valid_native_socket(transport_->fd())) {
            transport_.reset();
            return ErrorCode::SOCKET_IO_ERROR;
        }
        authority_ = bracketed_host(ip);
        authority_ += ':';
        authority_ += std::to_string(port);

        const Clock::time_point deadline =
            Clock::now() + std::chrono::milliseconds(options_.request_timeout_ms);
        const Expected<void> plaintext = await_plaintext(deadline);
        if (!plaintext) {
            close();
            return plaintext.error();
        }
        // The handshake is the only point where both facts hold at once: the peer agreed on a
        // protocol, and not one application byte has left. A protocol this client does not
        // speak is answered here, instead of by the peer's frame parser -- and over TLS, so is
        // *no* protocol: RFC 9113 section 3.2 makes ALPN part of speaking h2 over `https`, so a
        // handshake that settled on nothing is a server that declined, not an h2c endpoint.
        // (A plaintext dial negotiates nothing by definition and must keep working.)
        protocol_ = std::string(transport_->negotiated_protocol());
        if (!::tinyrpc::tls::alpn_permits_h2(protocol_) || (protocol_.empty() && tls_active())) {
            ::tinyrpc::tls::note_alpn_rejection(options_.metrics, ::tinyrpc::tls::AlpnRole::Client,
                                                protocol_);
            close();
            return ErrorCode::TLS_ALPN_MISMATCH;
        }
        std::string greeting(::tinyrpc::http2::internal::CLIENT_PREFACE);
        greeting += ::tinyrpc::http2::internal::make_settings_frame(client_settings(), 0);
        const Expected<void> sent = send_all(BufferView(greeting), deadline);
        if (!sent) {
            close();
            return sent.error();
        }
        // The peer's SETTINGS, and nothing else, is what makes the connection callable: until it
        // arrives the frame sizes and window this client would use are guesses.
        peer_ready_ = false;
        const Expected<void> settled = read_until([this]() { return peer_ready_; }, deadline);
        if (!settled) {
            close();
            return settled.error();
        }
        return make_ok();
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
        if (transport_ == nullptr || !peer_ready_) {
            return ErrorCode::CONNECTION_CLOSED;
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
        const std::uint32_t stream_id = stream.id();
        const Stream* record = find_stream(stream_id);
        if (record == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const Expected<void> body =
            write_data(stream_id, BufferView(framed.value()), record->deadline, true);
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

    // Waits for one stream's answer, reading this connection until it is complete, and decodes it.
    // The record leaves the table here, which is also what closes the stream: an id below
    // `next_stream_id_` with no record is one this client is finished with.
    Expected<CallResult> receive_stream(std::uint32_t stream_id) {
        const Stream* record = find_stream(stream_id);
        if (record == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const Clock::time_point deadline = record->deadline;
        const Expected<void> received =
            read_until([this, stream_id]() { return stream_done(stream_id); }, deadline);
        if (!received) {
            close();
            return received.error();
        }
        Stream answer = take_stream(stream_id);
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
        // A budget of zero means the one this connection was configured with. Either way it is
        // written as the header the peer reads *and* spent as the local deadline, so the two
        // numbers are never different and the far end never works towards a moment this client has
        // already stopped waiting at.
        const std::uint32_t budget_ms = timeout_ms == 0 ? options_.request_timeout_ms : timeout_ms;
        const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(budget_ms);
        const auto opened = start_stream(request_headers(path, extra_headers, budget_ms), deadline);
        if (!opened) {
            return opened.error();
        }
        return StreamHandle(this, opened.value());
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
        transport_.reset();
        incoming_.clear();
        streams_.clear();
        open_header_block_.reset();
        peer_ready_ = false;
        protocol_.clear();
        peer_ = ::tinyrpc::http2::internal::PeerSettings{};
        conn_send_window_ =
            static_cast<std::int64_t>(::tinyrpc::http2::internal::DEFAULT_INITIAL_WINDOW_SIZE);
        next_stream_id_ = 1;
        // A new connection is a peer that has said nothing about draining, and a latch kept from
        // the last one would refuse every stream this one is opened for.
        draining_ = false;
        last_answered_stream_ = 0;
    }

    bool connected() const noexcept { return transport_ != nullptr; }

    // What ALPN settled on, empty on a plaintext connection. `h2` is the only answer a server
    // that also speaks HTTP/1 gives when the call is allowed through.
    std::string_view negotiated_protocol() const noexcept { return protocol_; }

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
        // What the caller allowed this stream when it opened it. A handle writes under the same
        // budget as the call that would have owned the stream, not under one of its own.
        Clock::time_point deadline;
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

    static bool wait_ready(NativeSocket fd, bool readable, bool writable,
                           Clock::time_point deadline) {
        for (;;) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            if (remaining <= 0) {
                return false;
            }
            const int ready = wait_socket_ready(
                fd, readable, writable, remaining > 1000 ? 1000 : static_cast<int>(remaining));
            if (ready > 0) {
                return true;
            }
            if (ready == 0) {
                continue;  // the budget, not the wait, is what ends this
            }
            if (socket_error_interrupted(::tinyrpc::net::internal::last_socket_error())) {
                continue;
            }
            return false;
        }
    }

    // Drives a transport level handshake to completion. A plain socket is ready immediately, so
    // this costs one branch; a record layer needs several readiness turns, and only the socket
    // can say when. Nothing above this decides what to send before it returns, because what was
    // negotiated is only known once it does.
    Expected<void> await_plaintext(Clock::time_point deadline) {
        while (!transport_->plaintext_ready()) {
            // The empty write is what drives the handshake: it produces the next flight and
            // pushes what the record layer owes. That same call can be the one that finishes
            // it, so its verdict is read here -- waiting on a socket that has nothing left to
            // deliver would turn a finished handshake into a timeout.
            (void)transport_->write(BufferView{});
            if (transport_->plaintext_ready()) {
                break;
            }
            const std::optional<IoStatus> status = transport_->last_status();
            if (status == IoStatus::FAILED) {
                return ErrorCode::IO_ERROR;
            }
            if (status == IoStatus::PEER_CLOSED) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            if (!wait_ready(transport_->fd(), true, true, deadline)) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
        return make_ok();
    }

    // Writes what a caller asked for, and first whatever a control path queued: a reset for a
    // stream whose handle went away. Queueing it rather than writing it where it was decided keeps
    // the frame whole -- a write on a non blocking socket may take part of it, and a truncated
    // frame desyncs the connection -- so the queue leaves through the same loop as every other
    // frame.
    Expected<void> send_all(BufferView bytes, Clock::time_point deadline) {
        if (!reset_queue_.empty()) {
            std::string queued;
            queued.swap(reset_queue_);
            const Expected<void> flushed = write_raw(BufferView(queued), deadline);
            if (!flushed) {
                return flushed.error();
            }
        }
        return write_raw(bytes, deadline);
    }

    Expected<void> write_raw(BufferView bytes, Clock::time_point deadline) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const std::ptrdiff_t sent =
                transport_->write(BufferView(bytes.data() + offset, bytes.size() - offset));
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            const IoStatus status =
                sent == 0 ? IoStatus::WOULD_BLOCK
                          : ::tinyrpc::net::internal::io_status_after(
                                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
                if (!wait_ready(transport_->fd(), false, true, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                continue;
            }
            return ErrorCode::IO_ERROR;
        }
        return make_ok();
    }

    // Writes bytes as DATA frames on a stream that is already open: everything the caller hands
    // over goes out, sliced by the peer's frame size and by the two windows that bound it. Both
    // credits are spent as the frames leave, because both apply and the smaller one wins.
    Expected<void> write_data(std::uint32_t stream_id, BufferView bytes, Clock::time_point deadline,
                              bool end_stream) {
        BufferView pending = bytes;
        bool first = true;
        while (!pending.empty() || first) {
            Stream* stream = find_stream(stream_id);
            if (stream == nullptr) {
                // The stream went away under the write: its answer is already decided, and there
                // is nothing left to send it to. The connection is not what failed.
                return ErrorCode::INVALID_ARGUMENT;
            }
            std::int64_t allowed =
                std::min<std::int64_t>({stream->send_window, conn_send_window_,
                                        static_cast<std::int64_t>(peer_.max_frame_size)});
            if (allowed <= 0) {
                // Nothing may go out until the peer grants window. Reading is the only way that
                // grant arrives, so the frames that come meanwhile are processed here.
                if (!wait_ready(transport_->fd(), true, false, deadline)) {
                    return ErrorCode::CONNECTION_TIMEOUT;
                }
                const Expected<void> pumped = pump_frames(deadline);
                if (!pumped) {
                    return pumped.error();
                }
                continue;
            }
            const auto length = static_cast<std::size_t>(
                std::min<std::int64_t>(allowed, static_cast<std::int64_t>(pending.size())));
            // The frame that ends the stream is the one that carries the last of the bytes, and an
            // empty body still needs one frame to say so.
            const bool last = end_stream && length >= pending.size();
            const BufferView part = pending.subview(0, length);
            std::string frame;
            ::tinyrpc::http2::internal::append_frame(
                frame, ::tinyrpc::http2::internal::FrameType::Data,
                last ? ::tinyrpc::http2::internal::FLAG_END_STREAM : 0, stream_id,
                part.as_string_view());
            if (last) {
                stream->local_closed = true;
            }
            const Expected<void> sent = send_all(BufferView(frame), deadline);
            if (!sent) {
                return sent.error();
            }
            stream->send_window -= static_cast<std::int64_t>(length);
            conn_send_window_ -= static_cast<std::int64_t>(length);
            pending = pending.drop(length);
            first = false;
        }
        return make_ok();
    }

    // Part of a body its caller is still writing.
    Expected<void> send_stream_data(std::uint32_t stream_id, BufferView bytes) {
        const Stream* stream = find_stream(stream_id);
        if (stream == nullptr || stream->local_closed) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const Clock::time_point deadline = stream->deadline;
        const Expected<void> sent = write_data(stream_id, bytes, deadline, false);
        if (!sent) {
            if (!local_failure(sent.error())) {
                close();
            }
            return sent.error();
        }
        return make_ok();
    }

    // Ends a body: trailers as the second header block when the caller has any, an empty DATA
    // frame otherwise. Trailers are the only place fields may follow a stream's data.
    Expected<void> send_stream_end(std::uint32_t stream_id,
                                   const std::vector<HeaderField>& trailers) {
        Stream* stream = find_stream(stream_id);
        if (stream == nullptr || stream->local_closed) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        const Clock::time_point deadline = stream->deadline;
        std::vector<std::pair<std::string, std::string>> fields;
        for (const HeaderField& field : trailers) {
            // A pseudo header belongs to a head, not to trailers, and a field with no name is not
            // a field: both are dropped rather than written as something the peer must reject.
            if (field.name.empty() || field.name.front() == ':') {
                continue;
            }
            fields.emplace_back(field.name, field.value);
        }
        if (fields.empty()) {
            const Expected<void> ended = write_data(stream_id, BufferView(), deadline, true);
            if (!ended) {
                if (!local_failure(ended.error())) {
                    close();
                }
                return ended.error();
            }
            return make_ok();
        }
        const std::string block = encoder_.encode(fields);
        if (block.size() > peer_.max_frame_size) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        stream = find_stream(stream_id);
        if (stream == nullptr || stream->local_closed) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        stream->local_closed = true;
        std::string frame;
        ::tinyrpc::http2::internal::append_frame(frame,
                                                 ::tinyrpc::http2::internal::FrameType::Headers,
                                                 ::tinyrpc::http2::internal::FLAG_END_HEADERS |
                                                     ::tinyrpc::http2::internal::FLAG_END_STREAM,
                                                 stream_id, block);
        const Expected<void> sent = send_all(BufferView(frame), deadline);
        if (!sent) {
            close();
            return sent.error();
        }
        return make_ok();
    }

    // Reads whatever the socket has and handles every complete frame in it.
    Expected<void> pump_frames(Clock::time_point deadline) {
        std::uint8_t chunk[4096];
        for (;;) {
            const std::ptrdiff_t received =
                transport_->read(MutableBufferView(chunk, sizeof(chunk)));
            if (received > 0) {
                incoming_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            const IoStatus status = ::tinyrpc::net::internal::io_status_after(
                *transport_, ::tinyrpc::net::internal::last_socket_error());
            if (status == IoStatus::INTERRUPTED) {
                continue;
            }
            if (status == IoStatus::WOULD_BLOCK) {
                break;
            }
            if (status == IoStatus::PEER_CLOSED) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            return ErrorCode::IO_ERROR;
        }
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
            const Expected<void> handled = handle_frame(frame, payload, deadline);
            incoming_.consume(::tinyrpc::http2::internal::FRAME_HEADER_SIZE + frame.length);
            if (!handled) {
                return handled.error();
            }
        }
    }

    Expected<void> read_until(const std::function<bool()>& done, Clock::time_point deadline) {
        while (!done()) {
            // The transport is drained before the socket is armed for a wait: a record layer
            // answers from its own buffer first, and a stream it has already seen close says
            // the connection is gone. Waiting first would let a descriptor that cannot report
            // readiness turn that close into a timeout.
            const Expected<void> pumped = pump_frames(deadline);
            if (!pumped) {
                return pumped.error();
            }
            if (done()) {
                break;
            }
            if (!wait_ready(transport_->fd(), true, false, deadline)) {
                return ErrorCode::CONNECTION_TIMEOUT;
            }
        }
        return make_ok();
    }

    Expected<void> handle_frame(const ::tinyrpc::http2::internal::FrameHeader& frame,
                                BufferView payload, Clock::time_point deadline) {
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
                return handle_ping(frame, payload, deadline);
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
                finish_stream(*stream);
                stream->reply.status = GrpcStatus::Unavailable;
                stream->reply.status_message = "stream reset by the peer";
                if (error.value() == ::tinyrpc::http2::internal::FrameError::Cancel) {
                    stream->reply.status = GrpcStatus::Cancelled;
                }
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
                last_answered_stream_ = announced.value().last_stream_id;
                // The streams the peer has just said it will not answer are over now, and saying
                // so here is what keeps their callers from waiting out a deadline for a frame
                // that is not coming. The ones at or below the line keep reading: those are the
                // answers the peer promised.
                for (auto& entry : streams_) {
                    if (entry.first > last_answered_stream_ && !entry.second.finished) {
                        finish_stream(entry.second);
                        entry.second.reply.status = GrpcStatus::Unavailable;
                        entry.second.reply.status_message =
                            "the peer is going away and will not answer this stream";
                    }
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
        }
        peer_ready_ = true;
        const std::string ack = ::tinyrpc::http2::internal::make_settings_ack();
        return send_all(BufferView(ack), Clock::now() + std::chrono::milliseconds(1000));
    }

    Expected<void> handle_ping(const ::tinyrpc::http2::internal::FrameHeader& frame,
                               BufferView payload, Clock::time_point deadline) {
        if (payload.size() != 8) {
            return ErrorCode::HTTP2_MALFORMED_FRAME;
        }
        if (::tinyrpc::http2::internal::has_flag(frame, ::tinyrpc::http2::internal::FLAG_ACK)) {
            return make_ok();
        }
        std::array<std::uint8_t, 8> echoed{};
        std::memcpy(echoed.data(), payload.data(), echoed.size());
        const std::string ack = ::tinyrpc::http2::internal::make_ping(true, echoed);
        return send_all(BufferView(ack), deadline);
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
            finish_stream(stream);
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
                finish_stream(*stream);
            }
            return make_ok();
        }
        if (stream->body.size() + body.size() > options_.max_message_size + GRPC_PREFIX_SIZE) {
            // The declared length is checked again after the stream ends; this is the bound that
            // keeps a peer from filling memory before it gets there. The frame that crossed it is
            // still credited back to the connection, for the same reason as above.
            stream->send_error = ErrorCode::LIMIT_EXCEEDED;
            finish_stream(*stream);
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
        const Expected<void> sent = send_all(
            BufferView(credit), Clock::now() + std::chrono::milliseconds(CONTROL_WRITE_TIMEOUT_MS));
        if (!sent) {
            // One stream's write failure is that stream's verdict, not another's.
            stream->send_error = sent.error();
        }
        if (::tinyrpc::http2::internal::has_flag(frame,
                                                 ::tinyrpc::http2::internal::FLAG_END_STREAM)) {
            finish_stream(*stream);
        }
        return make_ok();
    }

    Stream* find_stream(std::uint32_t stream_id) {
        const auto found = streams_.find(stream_id);
        return found == streams_.end() ? nullptr : &found->second;
    }

    // Claims the next client id and registers its record before the request is written: a frame
    // that arrives while the request is still going out has to land somewhere.
    std::uint32_t open_stream_record(Clock::time_point deadline) {
        const std::uint32_t stream_id = next_stream_id_;
        next_stream_id_ += 2U;
        Stream fresh;
        fresh.id = stream_id;
        fresh.send_window = static_cast<std::int64_t>(peer_.initial_window_size);
        fresh.deadline = deadline;
        streams_.emplace(stream_id, std::move(fresh));
        return stream_id;
    }

    bool stream_done(std::uint32_t stream_id) const {
        const auto found = streams_.find(stream_id);
        return found != streams_.end() && found->second.finished;
    }

    // Takes the record out of the table, which is also what closes the stream.
    Stream take_stream(std::uint32_t stream_id) {
        const auto found = streams_.find(stream_id);
        if (found == streams_.end()) {
            return Stream{};
        }
        Stream taken = std::move(found->second);
        streams_.erase(found);
        return taken;
    }

    static void finish_stream(Stream& stream) noexcept { stream.finished = true; }

    // The connection survives these: this end refused the work, or the stream it was for is
    // already gone, and either way nothing was written that the peer has to be told about. A peer
    // that is draining refuses new streams for the same reason: what it will answer is still
    // worth reading, so the connection stays open until those answers are in.
    bool local_failure(ErrorCode code) const noexcept {
        return code == ErrorCode::RESOURCE_EXHAUSTED || code == ErrorCode::LIMIT_EXCEEDED ||
               code == ErrorCode::INVALID_ARGUMENT ||
               (code == ErrorCode::CONNECTION_CLOSED && draining_);
    }

    // RFC 9113 section 6.9: bytes that arrived against the connection's window are accounted for
    // even when the stream they came on is not one this client will read.
    Expected<void> return_connection_credit(std::size_t bytes) {
        if (bytes == 0) {
            return make_ok();
        }
        const std::string update =
            ::tinyrpc::http2::internal::make_window_update(0, static_cast<std::uint32_t>(bytes));
        return send_all(BufferView(update),
                        Clock::now() + std::chrono::milliseconds(CONTROL_WRITE_TIMEOUT_MS));
    }

    // RFC 9113 section 5.1: a frame about a stream this client has closed is a stream error about
    // a stream that is gone, not a reason to drop a connection other streams may be using --
    // which is what the single stream client had to do, having nowhere else to put the frame.
    Expected<void> refuse_closed_stream(const ::tinyrpc::http2::internal::FrameHeader& frame) {
        const std::string reset = ::tinyrpc::http2::internal::make_rst_stream(
            frame.stream_id, ::tinyrpc::http2::internal::FrameError::StreamClosed);
        return send_all(BufferView(reset),
                        Clock::now() + std::chrono::milliseconds(CONTROL_WRITE_TIMEOUT_MS));
    }

    // Writes the request head and hands back the id: the one place a stream starts, so the
    // ceiling the peer set is judged where every opening goes through it.
    Expected<std::uint32_t> start_stream(
        const std::vector<std::pair<std::string, std::string>>& headers,
        Clock::time_point deadline) {
        if (transport_ == nullptr || !peer_ready_) {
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
        const std::uint32_t stream_id = open_stream_record(deadline);
        std::string wire;
        ::tinyrpc::http2::internal::append_frame(
            wire, ::tinyrpc::http2::internal::FrameType::Headers,
            ::tinyrpc::http2::internal::FLAG_END_HEADERS, stream_id, block);
        const Expected<void> sent = send_all(BufferView(wire), deadline);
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

    // Tells the peer to stop and closes the stream here. The record goes even when the write
    // fails: its caller has said it does not want the answer, so holding a slot for it would only
    // spend the ceiling on a stream nobody reads.
    Expected<void> cancel_stream(std::uint32_t stream_id) {
        const auto found = streams_.find(stream_id);
        if (found == streams_.end()) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        streams_.erase(found);
        if (transport_ == nullptr) {
            return ErrorCode::CONNECTION_CLOSED;
        }
        const std::string reset = ::tinyrpc::http2::internal::make_rst_stream(
            stream_id, ::tinyrpc::http2::internal::FrameError::Cancel);
        return send_all(BufferView(reset),
                        Clock::now() + std::chrono::milliseconds(CONTROL_WRITE_TIMEOUT_MS));
    }

    // The same reset for the path that cannot wait: queued for the next write, and the record goes
    // now, because the slot is what another stream is waiting for.
    void abandon_stream(std::uint32_t stream_id) noexcept {
        if (streams_.erase(stream_id) == 0) {
            // The stream is already gone -- answered, cancelled, or reset by the peer -- so a
            // reset about it would be a frame the peer has to answer for nothing.
            return;
        }
        if (transport_ == nullptr) {
            return;
        }
        reset_queue_.append(::tinyrpc::http2::internal::make_rst_stream(
            stream_id, ::tinyrpc::http2::internal::FrameError::Cancel));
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
    std::unique_ptr<Transport> transport_;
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
    // Resets decided where nothing may wait -- a stream whose handle went away -- written by the
    // next call that writes anything.
    std::string reset_queue_;
    bool peer_ready_ = false;
};

}  // namespace tinyrpc::http2

#endif  // TINYRPC_HTTP2_CLIENT_HPP