// The one leg the harness could not make before the client facade existed: tinyrpc as the caller
// and grpc-go as the answer.
//
// Every other client leg in this harness has the C++ side answering. This one is the other way
// round, so a mistake in what this library *writes* -- a header block only its own decoder
// tolerates, a `grpc-timeout` in a unit nobody else uses, a message prefix it frames differently
// from everyone -- has nowhere to hide: grpc-go is the one reading it.
//
// Three checks, being the three things a caller cannot prove against itself: bytes that come back
// unchanged through another implementation's server transport, a status that is not OK arriving as
// the code this framework acts on, and an answer larger than the default flow-control window.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/client.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/rpc/grpc_client.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::Client;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::rpc::GrpcClient;
using tinyrpc::rpc::GrpcFailure;

int failures = 0;

void check(bool passed, const std::string& what) {
    if (passed) {
        std::printf("  --  %s\n", what.c_str());
        return;
    }
    std::fprintf(stderr, "FAILED: %s\n", what.c_str());
    ++failures;
}

// `tinyrpc.interop.Request`: bytes body (1), int32 size (2), int32 sleep_ms (3). Hand encoded for
// the same reason the Go side is hand decoded -- the fixture's messages are a bytes field and an
// int, and protoc in this build would be a codegen step that can break for reasons unrelated to
// the wire. The varint itself is the library's own, because a second implementation of it in a
// test tool is a second place where a truncated read can be wrong.
std::string encode_request(std::string_view body, std::int32_t size) {
    tinyrpc::Buffer out;
    if (!body.empty()) {
        tinyrpc::codec::internal::append_varint((1u << 3) | 2u, out);
        tinyrpc::codec::internal::append_length_prefixed(BufferView(body), out);
    }
    if (size != 0) {
        tinyrpc::codec::internal::append_varint((2u << 3) | 0u, out);
        tinyrpc::codec::internal::append_varint(static_cast<std::uint32_t>(size), out);
    }
    return std::string(out.view().as_string_view());
}

// `tinyrpc.interop.Reply` carries one field, so the first length-delimited field is the body and
// anything else means this tool and the fixture have drifted apart.
std::string decode_reply_body(std::string_view message) {
    BufferView remaining(message);
    if (remaining.empty()) {
        return {};
    }
    std::uint64_t key = 0;
    const Expected<std::size_t> key_read = tinyrpc::codec::internal::decode_varint(remaining, key);
    if (!key_read || (key >> 3) != 1 || (key & 7) != 2) {
        return {};
    }
    BufferView body;
    const Expected<std::size_t> body_read = tinyrpc::codec::internal::decode_length_prefixed(
        remaining.drop(key_read.value()), 16u * 1024u * 1024u, body);
    if (!body_read) {
        return {};
    }
    return std::string(body.as_string_view());
}

// The answer `Big` builds, so a byte that arrived from the wrong offset is caught rather than a
// length that merely looks right.
bool matches_pattern(std::string_view body) {
    for (std::size_t index = 0; index < body.size(); ++index) {
        if (body[index] != static_cast<char>('a' + index % 26)) {
            return false;
        }
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    std::string address;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--address" && index + 1 < argc) {
            address = argv[++index];
            continue;
        }
        std::fprintf(stderr, "unknown argument: %.*s\n", static_cast<int>(argument.size()),
                     argument.data());
        return 2;
    }
    const std::size_t separator = address.rfind(':');
    if (separator == std::string::npos || separator == 0 || separator + 1 >= address.size()) {
        std::fprintf(stderr, "--address host:port is required\n");
        return 2;
    }
    const std::string host = address.substr(0, separator);
    const long port = std::strtol(address.c_str() + separator + 1, nullptr, 10);
    if (port <= 0 || port > 65535) {
        std::fprintf(stderr, "--address has no usable port: %s\n", address.c_str());
        return 2;
    }

    // This side compresses its request. Compressing is the harder half to get wrong silently --
    // a framed message whose flag and `grpc-encoding` disagree, or a block another implementation
    // refuses -- and grpc-go is the decoder that would notice, because it is not ours.
    tinyrpc::http2::ClientOptions transport_options;
    transport_options.request_encoding = "gzip";
    transport_options.request_compressor = tinyrpc::compress::make_compressor("gzip", 1);
    if (transport_options.request_compressor == nullptr) {
        std::fprintf(stderr,
                     "the build has no gzip compressor; the compressed-call check has "
                     "nothing to send\n");
        return 1;
    }
    // And the reply half. An endpoint told this client accepts gzip is free to answer in it, and
    // one that does is the only way to see our own decoder read a foreign compressor's bytes. A
    // client that advertised nothing would have such a reply refused instead, which is why the
    // advertisement and the decoder come as one entry.
    auto reply_decoder = tinyrpc::compress::make_compressor("gzip", 1);
    if (reply_decoder != nullptr) {
        transport_options.accept_encodings.push_back({"gzip", std::move(reply_decoder)});
    }
    Client transport(transport_options);
    const Expected<void> connected = transport.connect(host, static_cast<std::uint16_t>(port));
    if (!connected) {
        const std::string why(tinyrpc::to_string(connected.error()));
        std::fprintf(stderr, "connect to %s: %s\n", address.c_str(), why.c_str());
        return 1;
    }
    GrpcClient client(transport);

    // 1. One unary call, so the request head block, the message framing and the trailers all cross.
    // The request is gzip-encoded: grpc-go has to decode it before its handler ever sees the
    // bytes, which is the one thing a test in this tree cannot prove about its own compressor.
    const std::string echo_request = encode_request("hello", 0);
    const auto echoed = client.call("tinyrpc.interop.Interop", "Echo", BufferView(echo_request));
    check(echoed.has_value() && decode_reply_body(echoed.value().message) == "hello",
          "Echo round trips its bytes through grpc-go with a gzip-encoded request");

    // 2. A status that is not OK, mapped to the code this framework acts on while the peer's own
    // status and message survive beside it.
    const std::string empty_request = encode_request("", 0);
    const auto refused = client.call("tinyrpc.interop.Interop", "Fail", BufferView(empty_request));
    const bool refused_ok =
        !refused.has_value() && refused.error().code == ErrorCode::NOT_FOUND &&
        refused.error().status.has_value() && *refused.error().status == GrpcStatus::NotFound &&
        refused.error().status_message.find("refuses this call") != std::string::npos;
    check(refused_ok, "Fail arrives as NOT_FOUND with the peer's message");
    if (!refused_ok && !refused.has_value()) {
        // Only on a failed check: the same line on a passing one reads like the failure it is not.
        std::printf("      log line: %s\n", tinyrpc::rpc::to_string(refused.error()).c_str());
    }

    // 3. An answer past the 64 KiB default window, decoded from what grpc-go actually wrote rather
    // than from a length this tool asked for and then believed.
    constexpr std::int32_t BIG_SIZE = 300000;
    const std::string big_request = encode_request("", BIG_SIZE);
    const auto big = client.call("tinyrpc.interop.Interop", "Big", BufferView(big_request));
    if (big.has_value()) {
        const std::string body = decode_reply_body(big.value().message);
        check(body.size() == static_cast<std::size_t>(BIG_SIZE) && matches_pattern(body),
              "Big returns 300000 bytes past the window, unaltered");
    } else {
        check(false, "Big returned a status: " + tinyrpc::rpc::to_string(big.error()));
    }

    transport.close();
    if (failures != 0) {
        std::fprintf(stderr, "%d facade check(s) failed\n", failures);
        return 1;
    }
    std::printf("facade client checks passed: 3\n");
    return 0;
}
