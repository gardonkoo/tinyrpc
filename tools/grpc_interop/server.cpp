// The endpoint a real client drives: grpcurl and grpc-go call the methods in
// `proto/interop.proto`, and the assertions live in `scripts/grpc_interop.sh` and
// `client/main.go` rather than here. This program is the fixture, so it does one thing per method
// and nothing else.
//
// Why a separate program instead of a test: the point of the exercise is a client from another
// language on the other end of a socket, which means a process, a port and a signed-off startup
// line the script can wait for. A test binary would have to fork itself to be drivable the same
// way.
//
// The descriptor reflection serves is built here, field by field, instead of being generated:
// `protoc --descriptor_set_out` would put a binary blob in the tree and a protoc version in the
// build, for a file whose whole content is three messages and one service. The builder below and
// `proto/interop.proto` are the same schema written twice, which is a real cost -- paid because
// the alternative is a fixture nobody can read in a diff.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/concurrency/thread_pool.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/grpc_reflection.hpp"
#include "tinyrpc/http2/grpc_reflection_service.hpp"
#include "tinyrpc/http2/grpc_wellknown.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::http2::GrpcHealth;
using tinyrpc::http2::GrpcMethodKind;
using tinyrpc::http2::GrpcReflection;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::GrpcStream;
using tinyrpc::http2::HealthStatus;
using tinyrpc::http2::Http2Server;

// The one service this fixture serves, named once: the routes, the health table and the
// descriptor all have to agree on it, and a client asserting `list` output reads the same string.
constexpr std::string_view SERVICE = "tinyrpc.interop.Interop";

// The header `EchoMeta` echoes, and the header it answers with. `x-interop-token` is not a
// reserved gRPC name, so it arrives as metadata and nothing in the stack consumes it first.
constexpr std::string_view REQUEST_METADATA = "x-interop-token";
constexpr std::string_view REPLY_METADATA = "x-interop-echo";

// The largest answer `Big` will build and the longest `Sleep` will wait. Both are the fixture's
// own bounds, not the library's: a client asking for more than this is asking a test corpus to
// behave like a load generator.
constexpr std::int64_t MAX_BIG_BYTES = 4 * 1024 * 1024;
constexpr std::int64_t MAX_SLEEP_MS = 10000;

namespace proto = tinyrpc::http2::reflection_detail;

std::string encoded_bytes_field(std::uint32_t field, std::string_view value) {
    std::string out;
    proto::append_string_field(out, field, value);
    return out;
}

std::string encoded_varint_field(std::uint32_t field, std::uint64_t value) {
    std::string out;
    proto::append_varint_field(out, field, value);
    return out;
}

// `Reply{body}`: the only message this fixture writes, and the same shape for every method.
std::string encode_reply(std::string_view body) {
    return encoded_bytes_field(1, body);
}

// `Request{body, size, sleep_ms}`, read leniently: a field the client omitted is its default, and
// a payload this program does not understand is an empty request rather than a failed call, since
// a fixture that refused malformed input would be testing its own parser.
struct FixtureRequest {
    std::string body;
    std::int64_t size = 0;
    std::int64_t sleep_ms = 0;
};

FixtureRequest decode_request(std::string_view payload) {
    FixtureRequest request;
    proto::Cursor cursor{payload, 0};
    while (!cursor.done()) {
        const auto tag = proto::next_tag(cursor);
        if (!tag) {
            return request;
        }
        const std::uint32_t field = tag.value().first;
        if (tag.value().second == 2 && field == 1) {
            const auto value = proto::next_length_delimited(cursor);
            if (!value) {
                return request;
            }
            request.body.assign(value.value());
            continue;
        }
        if (tag.value().second == 0 && (field == 2 || field == 3)) {
            const auto value = proto::next_varint(cursor);
            if (!value) {
                return request;
            }
            const std::int64_t wide = static_cast<std::int64_t>(value.value());
            if (field == 2) {
                request.size = wide;
            } else {
                request.sleep_ms = wide;
            }
            continue;
        }
        const auto skipped = proto::skip_field(cursor, tag.value().second);
        if (!skipped) {
            return request;
        }
    }
    return request;
}

// A printable pattern, so a client can check not just the length of a large answer but that the
// bytes are the ones this program built: a proxy that truncated and padded would pass a
// length-only check.
std::string pattern(std::int64_t size) {
    std::string out(static_cast<std::size_t>(size), '\0');
    for (std::size_t index = 0; index < out.size(); ++index) {
        out[index] = static_cast<char>('a' + static_cast<char>(index % 26));
    }
    return out;
}

// ---- the descriptor ------------------------------------------------------
//
// `FileDescriptorProto`: name (1), package (2), message_type (4), service (6), syntax (12).
// `DescriptorProto`: name (1), field (2). `FieldDescriptorProto`: name (1), number (3), label
// (4), type (5). `ServiceDescriptorProto`: name (1), method (2). `MethodDescriptorProto`: name
// (1), input_type (2), output_type (3), client_streaming (5), server_streaming (6).

// The two flags a streaming method needs and a unary one leaves out. They are booleans encoded as
// varints, and they are the only place a client that reads the descriptor instead of a proto file
// learns that a method is a stream: grpcurl decides that from `server_streaming` here, before it
// sends a byte.
//
// Field numbers and types are the protobuf constants: label optional is 1, type int32 is 5 and
// type bytes is 12. Type names are fully qualified with a leading dot, which is how a descriptor
// names a message in the same file.

constexpr std::uint64_t LABEL_OPTIONAL = 1;
constexpr std::uint64_t TYPE_INT32 = 5;
constexpr std::uint64_t TYPE_BYTES = 12;

std::string field_descriptor(std::string_view name, std::uint64_t number, std::uint64_t type) {
    std::string out = encoded_bytes_field(1, name);
    out += encoded_varint_field(3, number);
    out += encoded_varint_field(4, LABEL_OPTIONAL);
    out += encoded_varint_field(5, type);
    return out;
}

std::string message_descriptor(std::string_view name, const std::vector<std::string>& fields) {
    std::string out = encoded_bytes_field(1, name);
    for (const std::string& field : fields) {
        out += encoded_bytes_field(2, field);
    }
    return out;
}

std::string method_descriptor(std::string_view name, std::string_view input,
                              std::string_view output, bool client_streaming = false,
                              bool server_streaming = false) {
    std::string out = encoded_bytes_field(1, name);
    out += encoded_bytes_field(2, input);
    out += encoded_bytes_field(3, output);
    if (client_streaming) {
        out += encoded_varint_field(5, 1);
    }
    if (server_streaming) {
        out += encoded_varint_field(6, 1);
    }
    return out;
}

std::string interop_descriptor() {
    const std::string request = ".tinyrpc.interop.Request";
    const std::string reply = ".tinyrpc.interop.Reply";
    std::string messages = encoded_bytes_field(
        4, message_descriptor("Request", {field_descriptor("body", 1, TYPE_BYTES),
                                          field_descriptor("size", 2, TYPE_INT32),
                                          field_descriptor("sleep_ms", 3, TYPE_INT32)}));
    messages += encoded_bytes_field(
        4, message_descriptor("Reply", {field_descriptor("body", 1, TYPE_BYTES)}));

    std::string service = encoded_bytes_field(1, "Interop");
    for (const std::string_view method : {"Echo", "Fail", "Big", "EchoMeta", "Sleep"}) {
        service += encoded_bytes_field(2, method_descriptor(method, request, reply));
    }
    service +=
        encoded_bytes_field(2, method_descriptor("ServerStream", request, reply, false, true));
    service +=
        encoded_bytes_field(2, method_descriptor("ClientStream", request, reply, true, false));
    service += encoded_bytes_field(2, method_descriptor("BidiStream", request, reply, true, true));
    service += encoded_bytes_field(2, method_descriptor("Window", request, reply, false, true));
    messages += encoded_bytes_field(6, service);

    std::string file = encoded_bytes_field(1, "interop.proto");
    file += encoded_bytes_field(2, "tinyrpc.interop");
    file += messages;
    file += encoded_bytes_field(12, "proto3");
    return file;
}

// ---- the handlers --------------------------------------------------------

// Every method dispatches on the last path segment, so a route registered per method and one
// handler that switches produce the same answer -- and the switch is where a reader looks for
// what each method does.
GrpcReply dispatch(const GrpcRequest& request) {
    const std::string_view path = request.path;
    const std::size_t slash = path.rfind('/');
    const std::string_view method = slash == std::string_view::npos ? path : path.substr(slash + 1);
    const FixtureRequest decoded = decode_request(request.message);

    if (method == "Echo") {
        GrpcReply reply;
        reply.message = encode_reply(decoded.body);
        return reply;
    }
    if (method == "Fail") {
        GrpcReply reply;
        reply.status = GrpcStatus::NotFound;
        reply.status_message = "the fixture refuses this call on purpose";
        // One `Any` beside the message: the client can read the sentence from the trailers and
        // the structured detail from `grpc-status-details-bin` without either being a string
        // this fixture invented on the wire.
        reply.status_details.push_back(
            {"type.googleapis.com/tinyrpc.interop.Reply", encode_reply("refused")});
        return reply;
    }
    if (method == "Big") {
        const std::int64_t size = decoded.size <= 0 ? 300000 : decoded.size;
        GrpcReply reply;
        reply.message = encode_reply(pattern(size > MAX_BIG_BYTES ? MAX_BIG_BYTES : size));
        return reply;
    }
    if (method == "EchoMeta") {
        GrpcReply reply;
        reply.message = encode_reply(decoded.body);
        for (const auto& field : request.metadata) {
            if (field.name == REQUEST_METADATA) {
                reply.metadata.emplace_back(std::string(REPLY_METADATA), field.value);
            }
        }
        return reply;
    }
    if (method == "Sleep") {
        const std::int64_t wait = decoded.sleep_ms <= 0 ? 1000 : decoded.sleep_ms;
        std::this_thread::sleep_for(std::chrono::milliseconds(
            static_cast<std::uint64_t>(wait > MAX_SLEEP_MS ? MAX_SLEEP_MS : wait)));
        GrpcReply reply;
        reply.message = encode_reply("slept");
        return reply;
    }
    GrpcReply reply;
    reply.status = GrpcStatus::Unimplemented;
    reply.status_message = "the fixture serves Echo, Fail, Big, EchoMeta and Sleep";
    return reply;
}

// ---- the streaming handlers ----------------------------------------------
//
// Four methods, one transport fact each, the same way the unary five work:
//   ServerStream - one request, three answers, in order, on one call.
//   ClientStream - three requests then a half-close, and one answer saying what arrived.
//   BidiStream   - a reply for each request, while the peer is still sending.
//   Window       - eight to a hundred and more messages the server writes without reading, so a
//                  client slower than the server is the case that is actually exercised.

// The fixture's own bounds, for the same reason `MAX_BIG_BYTES` is one: a corpus asked to behave
// like a load generator stops being a corpus.
constexpr std::int64_t MAX_STREAM_MESSAGES = 64;
constexpr std::int64_t MAX_WINDOW_MESSAGES = 4096;
constexpr std::size_t DEFAULT_WINDOW_CHUNK = 8 * 1024;

// A request field read leniently: absent means the fixture's default, absurd means the bound.
std::int64_t bounded(std::int64_t value, std::int64_t fallback, std::int64_t limit) {
    if (value <= 0) {
        return fallback;
    }
    return value > limit ? limit : value;
}

// `body#N`: the index rides in the body, so a client can prove the order and not just the count.
std::string indexed_body(std::string_view base, std::int64_t index) {
    std::string out(base);
    out.push_back('#');
    out.append(std::to_string(index));
    return out;
}

// Sleeps in slices while asking whether the call is still running. A handler that slept through a
// deadline would hold its worker for the whole nap with nothing left to answer, which is the one
// thing a streaming fixture must not do quietly.
bool pause_unless_cancelled(const GrpcStream& stream, std::int64_t milliseconds) {
    constexpr std::int64_t SLICE_MS = 20;
    for (std::int64_t left = milliseconds; left > 0; left -= SLICE_MS) {
        if (stream.cancelled()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(left < SLICE_MS ? left : SLICE_MS));
    }
    return !stream.cancelled();
}

// The last path segment, which is the method: the streaming counterpart of `dispatch()`.
std::string_view stream_method(const GrpcStream& stream) {
    const std::string& path = stream.path();
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos ? std::string_view(path)
                                      : std::string_view(path).substr(slash + 1);
}

void stream_dispatch(GrpcStream stream) {
    const std::string_view method = stream_method(stream);

    if (method == "ServerStream") {
        Buffer request;
        const auto first = stream.recv(request);
        if (!first || !first.value()) {
            (void)stream.finish();
            return;
        }
        const FixtureRequest decoded = decode_request(request.view().as_string_view());
        const std::int64_t count = bounded(decoded.size, 3, MAX_STREAM_MESSAGES);
        const std::int64_t pause = bounded(decoded.sleep_ms, 0, MAX_SLEEP_MS);
        for (std::int64_t index = 0; index < count; ++index) {
            // Between messages rather than before the first: the client's first answer must not
            // depend on a nap, or every leg using this method would pay for the deadline one.
            if (index > 0 && pause > 0 && !pause_unless_cancelled(stream, pause)) {
                return;
            }
            const std::string body = encode_reply(indexed_body(decoded.body, index));
            if (!stream.send(BufferView(body))) {
                return;
            }
        }
        (void)stream.finish();
        return;
    }

    if (method == "ClientStream") {
        // The reply names what arrived, in order: a client that sent five messages and was
        // answered "abc" is the only way to see that the queue kept them rather than one of them.
        std::string joined;
        while (true) {
            Buffer message;
            const auto more = stream.recv(message);
            if (!more) {
                return;
            }
            if (!more.value()) {
                break;
            }
            joined.append(decode_request(message.view().as_string_view()).body);
        }
        const std::string body = encode_reply(joined);
        if (!stream.send(BufferView(body))) {
            return;
        }
        (void)stream.finish();
        return;
    }

    if (method == "BidiStream") {
        // One answer per request, written before the next read: an echo that answered after the
        // half-close would still pass a count check and would not be a bidirectional call.
        while (true) {
            Buffer message;
            const auto more = stream.recv(message);
            if (!more) {
                return;
            }
            if (!more.value()) {
                break;
            }
            const std::string body =
                encode_reply(decode_request(message.view().as_string_view()).body);
            if (!stream.send(BufferView(body))) {
                return;
            }
        }
        (void)stream.finish();
        return;
    }

    if (method == "Window") {
        Buffer request;
        const auto first = stream.recv(request);
        if (!first || !first.value()) {
            (void)stream.finish();
            return;
        }
        const FixtureRequest decoded = decode_request(request.view().as_string_view());
        const std::int64_t count = bounded(decoded.size, 16, MAX_WINDOW_MESSAGES);
        // The same payload every time: a reader that lost a message and read another twice would
        // see a plausible stream, so the client counts instead, and checks the length.
        const std::string chunk = decoded.body.empty()
                                      ? pattern(static_cast<std::int64_t>(DEFAULT_WINDOW_CHUNK))
                                      : decoded.body;
        const std::string body = encode_reply(chunk);
        for (std::int64_t index = 0; index < count; ++index) {
            // No read in this loop: the server writes `count` messages as fast as the peer's
            // window allows, which is what a slow reader has to survive.
            if (!stream.send(BufferView(body))) {
                return;
            }
        }
        (void)stream.finish();
        return;
    }

    (void)stream.fail(tinyrpc::ErrorCode::NOT_SUPPORTED);
}

// `/tinyrpc.interop.Interop/Method`, built once: the two registration loops below and the
// descriptor above are three views of one fixture and must not disagree about the shape.
std::string grpc_path(std::string_view method) {
    std::string path;
    path.reserve(SERVICE.size() + method.size() + 2);
    path.push_back('/');
    path.append(SERVICE);
    path.push_back('/');
    path.append(method);
    return path;
}

std::uint16_t parse_port(std::string_view text, bool& ok) {
    ok = false;
    if (text.empty()) {
        return 0;
    }
    std::uint32_t port = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return 0;
        }
        port = port * 10U + static_cast<std::uint32_t>(character - '0');
        if (port > 65535U) {
            return 0;
        }
    }
    ok = true;
    return static_cast<std::uint16_t>(port);
}

// The `[tls]` section a deployment would write, built from the two files a harness can hand over
// instead: a fixture that read an INI would move the interesting part of the test -- which
// material, which ALPN -- into a file the script has to write anyway. The three material fields are
// paths, the same strings the `[tls]` section carries, so the provider opens them itself and a
// missing file fails where a deployment's would.
tinyrpc::Expected<tinyrpc::tls::Assembly> make_tls(const std::string& certificate,
                                                   const std::string& key,
                                                   const std::string& provider) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    if (!provider.empty()) {
        settings.provider = provider;
    }
    settings.options.role = tinyrpc::tls::Role::Server;
    settings.options.certificate_chain = certificate;
    settings.options.private_key = key;
    // `h2` and nothing else. The endpoint refuses a negotiation it cannot speak, so offering
    // `http/1.1` here would turn a client's version mistake into a fixture-side one.
    settings.options.alpn = {"h2"};
    return tinyrpc::tls::make_assembly(settings);
}

}  // namespace

int main(int argc, char** argv) {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::string certificate;
    std::string key;
    std::string provider;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];
        if (argument == "--listen" && index + 1 < argc) {
            host = argv[++index];
            continue;
        }
        if (argument == "--port" && index + 1 < argc) {
            bool ok = false;
            port = parse_port(argv[++index], ok);
            if (!ok) {
                std::fprintf(stderr, "--port needs a number in 0..65535\n");
                return 2;
            }
            continue;
        }
        if (argument == "--tls-cert" && index + 1 < argc) {
            certificate = argv[++index];
            continue;
        }
        if (argument == "--tls-key" && index + 1 < argc) {
            key = argv[++index];
            continue;
        }
        if (argument == "--tls-provider" && index + 1 < argc) {
            provider = argv[++index];
            continue;
        }
        std::fprintf(stderr,
                     "usage: %s [--listen HOST] [--port PORT] [--tls-cert PEM --tls-key PEM "
                     "[--tls-provider NAME]]\n",
                     argv[0]);
        std::fprintf(stderr, "  --port 0 asks the kernel for a free port and prints it\n");
        std::fprintf(stderr,
                     "  the two --tls files turn the fixture into an https listener with alpn "
                     "h2; giving one without the other is refused\n");
        return 2;
    }
    if (certificate.empty() != key.empty()) {
        std::fprintf(stderr, "--tls-cert and --tls-key are given together or not at all\n");
        return 2;
    }

    tinyrpc::DefaultReactor reactor;
    const tinyrpc::Expected<void> opened = reactor.open();
    if (!opened) {
        const std::string_view why = tinyrpc::to_string(opened.error());
        std::fprintf(stderr, "cannot open the reactor: %.*s\n", static_cast<int>(why.size()),
                     why.data());
        return 1;
    }

    // A streaming route parks its handler in `recv()`, and a reactor thread that parked would
    // stop serving every other connection on it. So the fixture gives the endpoint a pool, exactly
    // as a deployment that answers streaming methods has to; a streaming route without one is
    // answered INTERNAL rather than run on the reactor.
    auto handler_pool = std::make_shared<tinyrpc::ThreadPool>();
    const tinyrpc::Expected<void> pool_started = handler_pool->start();
    if (!pool_started) {
        std::fprintf(stderr, "cannot start the handler pool\n");
        return 1;
    }

    Http2Server::Options options;
    options.handler_pool = handler_pool;
    // The harness has a leg that calls this endpoint with `grpc-accept-encoding: gzip` and reads
    // the answer, and a leg is only evidence when the capability behind it is switched on. Left
    // empty, this endpoint answers identity for every call and the leg would compare bytes that
    // were never compressed -- a check that passes by not testing what it names. So the fixture
    // configures what it is asked to demonstrate, and the harness asserts the header it produces.
    options.grpc_compression.encoding = "gzip";
    options.grpc_compression.compressor = tinyrpc::compress::make_compressor("gzip", 1);
    if (options.grpc_compression.compressor == nullptr) {
        std::fprintf(stderr,
                     "the build has no gzip compressor; the harness's gzip leg has nothing "
                     "to exercise\n");
        handler_pool->stop();
        return 1;
    }
    bool tls_on = !certificate.empty();
    if (tls_on) {
        const auto assembly = make_tls(certificate, key, provider);
        if (!assembly) {
            tinyrpc::log::logger().flush();
            const std::string_view why = tinyrpc::to_string(assembly.error());
            std::fprintf(stderr, "the [tls] material does not resolve: %.*s\n",
                         static_cast<int>(why.size()), why.data());
            return 1;
        }
        options.tls = assembly.value();
    }

    Http2Server server(reactor, options);
    // One route per method, so `/grpc.reflection`-style discovery derives the same service the
    // descriptor names: the table and the file are two views of one fixture.
    for (const std::string_view method : {"Echo", "Fail", "Big", "EchoMeta", "Sleep"}) {
        (void)server.route(grpc_path(method),
                           [](const GrpcRequest& request) { return dispatch(request); });
    }

    // The same service, answered message by message. The shape is declared here because the wire
    // does not carry it: the endpoint refuses a second request on `ServerStream` and a second
    // answer on `ClientStream`, and it is this table that says which method is which.
    struct StreamMethod {
        std::string_view name;
        GrpcMethodKind kind;
    };
    for (const StreamMethod& method :
         {StreamMethod{"ServerStream", GrpcMethodKind::ServerStreaming},
          StreamMethod{"ClientStream", GrpcMethodKind::ClientStreaming},
          StreamMethod{"BidiStream", GrpcMethodKind::Bidi},
          StreamMethod{"Window", GrpcMethodKind::ServerStreaming}}) {
        (void)server.route_stream(
            grpc_path(method.name), [](GrpcStream stream) { stream_dispatch(std::move(stream)); },
            method.kind);
    }

    // Health reports the one service this program serves. The empty name is the server itself,
    // which `GrpcHealth` answers SERVING for whether or not a deployment registers it.
    GrpcHealth health;
    (void)health.set_status(std::string(SERVICE), HealthStatus::Serving);
    health.attach(server);

    // Reflection is what makes `grpcurl` work with no `-proto`: the service list comes from the
    // routes above and the descriptor from `interop_descriptor()`.
    GrpcReflection reflection(&server);
    if (!reflection.add_file("interop.proto", interop_descriptor())) {
        std::fprintf(stderr,
                     "the fixture descriptor does not parse; the builder and the file "
                     "above have drifted apart\n");
        return 1;
    }
    reflection.attach(server);

    const tinyrpc::Expected<void> started = server.start(host, port);
    if (!started) {
        tinyrpc::log::logger().flush();
        const std::string_view why = tinyrpc::to_string(started.error());
        std::fprintf(stderr, "cannot listen on %s:%u: %.*s\n", host.c_str(),
                     static_cast<unsigned>(server.port()), static_cast<int>(why.size()),
                     why.data());
        return 1;
    }

    // The line the script waits for, and the only thing it parses out of this program: the port
    // the kernel chose when `--port 0` was asked for, so two runs cannot collide. `tls` follows on
    // a second line rather than in the address, so the parser stays the one it already was.
    std::fprintf(stdout, "grpc interop fixture listening on %s:%u\n", host.c_str(),
                 static_cast<unsigned>(server.port()));
    if (tls_on) {
        std::fprintf(stdout, "grpc interop fixture is serving over tls, alpn h2\n");
    }
    std::fflush(stdout);

    // The loop owns the reactor thread for the rest of the run. The harness kills this process
    // when its legs are done, which is what stops the endpoint: a fixture that decided its own
    // lifetime would need an idle timer to guess at what the script already knows.
    (void)reactor.run();
    // Unreachable in practice -- the harness kills this process when its legs are done -- and kept
    // so the pool is stopped the way a program that owned its own lifetime would stop it.
    handler_pool->stop();
    return 0;
}
