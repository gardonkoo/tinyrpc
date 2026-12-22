// The headers a gRPC call carries of its own, on both sides.
//
// Two halves, because the two things that can go wrong are different: the class that holds
// them has to bound and filter what a peer sent (a peer picks the names, the sizes and the
// count), and the bridge has to put them where a handler can read them and render whatever the
// call leaves for the reply. The second half is proven against a real service table and the
// interceptor chain, with no socket: what is being tested is the wiring, not the transport.
#include "tinyrpc/rpc/peer_metadata.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/internal/hpack.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/grpc_bridge.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::GrpcStatus;
using tinyrpc::http2::HeaderField;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::current_call;
using tinyrpc::rpc::GrpcBridge;
using tinyrpc::rpc::Interceptor;
using tinyrpc::rpc::Next;
using tinyrpc::rpc::PeerMetadata;
using tinyrpc::rpc::ReplyMetadata;
using tinyrpc::rpc::RpcServer;

// ---------------------------------------------------------------------------
// What the peer sent.
// ---------------------------------------------------------------------------

TEST(PeerMetadataTest, FoldsNamesAndReadsThemBackInAnyCase) {
    PeerMetadata headers;
    ASSERT_TRUE(headers.add("X-Request-Id", "req-1"));
    EXPECT_EQ(headers.size(), 1U);
    EXPECT_EQ(headers.bytes(), std::string_view("x-request-id").size() + 5U);
    EXPECT_EQ(headers.get("x-request-id"), "req-1");
    EXPECT_EQ(headers.get("X-REQUEST-ID"), "req-1") << "a lookup may be written in any case";
    EXPECT_EQ(headers.get("x-absent"), "");
    EXPECT_FALSE(headers.contains("x-absent"));
    EXPECT_TRUE(headers.contains("x-request-id"));
    // Stored folded, because that is the spelling every other layer of this tree uses.
    ASSERT_EQ(headers.entries().size(), 1U);
    EXPECT_EQ(headers.entries().front().first, "x-request-id");
}

TEST(PeerMetadataTest, KeepsRepeatedNamesAndAnswersWithTheFirst) {
    PeerMetadata headers;
    ASSERT_TRUE(headers.add("x-tag", "a"));
    ASSERT_TRUE(headers.add("x-tag", "b"));
    EXPECT_EQ(headers.size(), 2U) << "a caller may send one key twice; merging is not our call";
    EXPECT_EQ(headers.get("x-tag"), "a") << "the first is what a gateway would forward";
}

TEST(PeerMetadataTest, DropsTheFieldsTheProtocolOwns) {
    PeerMetadata headers;
    // Pseudo, connection specific, protocol owned, credential, framing: none of these is the
    // caller's to hand a handler.
    for (const std::string_view name :
         {":path", "connection", "grpc-timeout", "grpc-status", "grpc-encoding", "authorization",
          "x-tinyrpc-token", "content-type", "content-length", "te", "host"}) {
        EXPECT_FALSE(headers.add(name, "v")) << "kept " << name;
    }
    EXPECT_TRUE(headers.empty());
    EXPECT_TRUE(headers.add("user-agent", "grpc-go/1.70"));
    EXPECT_TRUE(headers.add("x-b3-traceid", "abc"));
}

TEST(PeerMetadataTest, DropsAnEntryPastEitherBudget) {
    PeerMetadata entries;
    for (std::size_t index = 0; index < tinyrpc::GRPC_METADATA_MAX_ENTRIES; ++index) {
        ASSERT_TRUE(entries.add("x-" + std::to_string(index), "v")) << "entry " << index;
    }
    EXPECT_EQ(entries.size(), tinyrpc::GRPC_METADATA_MAX_ENTRIES);
    EXPECT_FALSE(entries.add("x-one-too-many", "v")) << "the count is a cap, not a suggestion";

    // One value past the per-entry limit, and the same length of name accepted: the limit is
    // on what arrived, so a peer cannot spend the budget with a single header.
    PeerMetadata values;
    const std::string oversized(tinyrpc::GRPC_METADATA_MAX_VALUE_LENGTH + 1U, 'v');
    EXPECT_FALSE(values.add("x-long", oversized));
    EXPECT_TRUE(values.add("x-long", std::string(tinyrpc::GRPC_METADATA_MAX_VALUE_LENGTH, 'v')));

    // The byte budget binds before the count does when every entry is a large one.
    PeerMetadata bytes;
    const std::string longest_name(tinyrpc::GRPC_METADATA_MAX_NAME_LENGTH, 'n');
    const std::string longest_value(tinyrpc::GRPC_METADATA_MAX_VALUE_LENGTH, 'v');
    std::size_t accepted = 0;
    while (bytes.add(longest_name, longest_value)) {
        ++accepted;
    }
    EXPECT_LT(accepted, tinyrpc::GRPC_METADATA_MAX_ENTRIES) << "the byte budget bound first";
    EXPECT_GT(accepted, 0U);
    EXPECT_LE(bytes.bytes(), tinyrpc::GRPC_METADATA_MAX_BYTES);
}

TEST(PeerMetadataTest, RefusesANameOrValueThatIsNotAHeader) {
    PeerMetadata headers;
    EXPECT_FALSE(headers.add("bad name", "v")) << "a space is not a field name byte";
    EXPECT_FALSE(headers.add("", "v"));
    EXPECT_FALSE(headers.add("x-crlf", "a\r\nb")) << "a folded line is a header injection";
    EXPECT_TRUE(headers.empty());
    // A name one byte past the name limit, spelled in upper case, is measured folded.
    EXPECT_FALSE(headers.add(std::string(tinyrpc::GRPC_METADATA_MAX_NAME_LENGTH + 1U, 'A'), "v"));
}

TEST(PeerMetadataTest, AnswersWithOneEmptyInstanceWhenTheTransportHadNone) {
    // The accessor in CallContext answers with this, so a handler needs no null check.
    EXPECT_TRUE(PeerMetadata::none().empty());
    EXPECT_EQ(PeerMetadata::none().get("x-anything"), "");
    EXPECT_EQ(&PeerMetadata::none(), &PeerMetadata::none()) << "one instance, not a new one";
}

// ---------------------------------------------------------------------------
// What the call wants to say back.
// ---------------------------------------------------------------------------

TEST(ReplyMetadataTest, SetsFoldsAndReplaces) {
    ReplyMetadata headers;
    ASSERT_TRUE(headers.set("X-Tinyrpc-Shard", "7"));
    EXPECT_EQ(headers.entries().front().first, "x-tinyrpc-shard");
    ASSERT_TRUE(headers.set("x-tinyrpc-shard", "8")) << "the same name is a replacement";
    EXPECT_EQ(headers.size(), 1U);
    EXPECT_EQ(headers.entries().front().second, "8");
    EXPECT_EQ(headers.bytes(),
              std::string_view("x-tinyrpc-shard").size() + std::string_view("8").size());
    headers.clear();
    EXPECT_TRUE(headers.empty());
    EXPECT_EQ(headers.bytes(), 0U);
}

TEST(ReplyMetadataTest, RefusesWhatTheEndpointOwnsAndWhatDoesNotFit) {
    ReplyMetadata headers;
    for (const std::string_view name :
         {"grpc-status", "content-type", "authorization", "connection", ":status"}) {
        EXPECT_FALSE(headers.set(name, "v")) << "kept " << name;
    }
    EXPECT_TRUE(headers.empty());

    // An oversized value is refused and an earlier value for the name survives: half an
    // update reads worse than the old answer.
    ASSERT_TRUE(headers.set("x-note", "kept"));
    EXPECT_FALSE(
        headers.set("x-note", std::string(tinyrpc::GRPC_METADATA_MAX_VALUE_LENGTH + 1U, 'v')));
    EXPECT_EQ(headers.entries().front().second, "kept");

    // The count is a cap.
    ReplyMetadata many;
    for (std::size_t index = 0; index < tinyrpc::GRPC_REPLY_METADATA_MAX_ENTRIES; ++index) {
        ASSERT_TRUE(many.set("x-r" + std::to_string(index), "v")) << "entry " << index;
    }
    EXPECT_FALSE(many.set("x-r-one-too-many", "v"));
}

// ---------------------------------------------------------------------------
// The wiring: headers in through the chain, headers out through the reply.
// ---------------------------------------------------------------------------

// One bridge call against a real service table, with the caller's headers and one reply
// header. The handler reads the call it is serving rather than taking a parameter, which is
// the whole point of current_call(): the handler signature every service in this tree uses
// has no room for it.
TEST(GrpcBridgeMetadataTest, CarriesTheCallersHeadersInAndTheReplysOut) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    std::string seen_by_link;
    RpcServer::Options options;
    options.interceptors.add(
        Interceptor([&seen_by_link](CallContext& context, const Next& next) -> Expected<Buffer> {
            seen_by_link = std::string(context.peer_metadata().get("x-request-id"));
            return next();
        }));
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_service(
                       "meta.Meta",
                       [](std::string_view, BufferView) -> Expected<Buffer> {
                           const CallContext* call = current_call();
                           EXPECT_NE(call, nullptr) << "a handler runs inside a call";
                           std::string body = "no-call";
                           if (call != nullptr) {
                               body = std::string(call->peer_metadata().get("x-tenant"));
                               EXPECT_NE(call->reply_metadata(), nullptr);
                               if (call->reply_metadata() != nullptr) {
                                   EXPECT_TRUE(call->reply_metadata()->set("x-tinyrpc-shard", "7"));
                               }
                           }
                           Buffer reply;
                           reply.append(body);
                           return reply;
                       })
                    .has_value());

    GrpcBridge bridge(rpc);
    GrpcRequest request;
    request.path = "/meta.Meta/Once";
    request.message = "hi";
    request.metadata.push_back(HeaderField{"x-request-id", "req-1"});
    request.metadata.push_back(HeaderField{"X-Tenant", "acme"});
    request.metadata.push_back(HeaderField{"grpc-timeout", "100m"});
    request.metadata.push_back(HeaderField{"authorization", "Bearer s3cret"});

    const GrpcReply reply = bridge.call(request);
    ASSERT_EQ(reply.status, GrpcStatus::Ok);
    EXPECT_EQ(seen_by_link, "req-1") << "a link reads the same headers the handler does";
    EXPECT_EQ(reply.message, "acme") << "a header arrives folded, so any case is found";
    ASSERT_EQ(reply.metadata.size(), 1U);
    EXPECT_EQ(reply.metadata.front().first, "x-tinyrpc-shard");
    EXPECT_EQ(reply.metadata.front().second, "7");
    EXPECT_EQ(current_call(), nullptr) << "the call ends with the handler";
}

// A call that failed carries no headers claiming what it did: the bridge renders them only
// after the answer exists.
TEST(GrpcBridgeMetadataTest, RendersNoHeadersForACallThatFailed) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.interceptors.add(
        Interceptor([](CallContext& context, const Next& next) -> Expected<Buffer> {
            EXPECT_TRUE(context.reply_metadata()->set("x-tinyrpc-shard", "7"));
            return next();
        }));
    RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_service("bad.Bad",
                                     [](std::string_view, BufferView) -> Expected<Buffer> {
                                         return ErrorCode::INVALID_ARGUMENT;
                                     })
                    .has_value());

    GrpcBridge bridge(rpc);
    GrpcRequest request;
    request.path = "/bad.Bad/Once";
    request.message = "hi";
    const GrpcReply reply = bridge.call(request);
    EXPECT_EQ(reply.status, GrpcStatus::InvalidArgument);
    EXPECT_TRUE(reply.metadata.empty());
}

// The other way in: a request with no headers at all still answers, and the handler's view of
// them is the empty instance rather than a null dereference.
TEST(GrpcBridgeMetadataTest, AnswersARequestThatCarriedNoHeaders) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer rpc(reactor);
    ASSERT_TRUE(rpc.register_service("bare.Bare",
                                     [](std::string_view, BufferView) -> Expected<Buffer> {
                                         const CallContext* call = current_call();
                                         EXPECT_NE(call, nullptr);
                                         std::string body =
                                             call != nullptr && call->peer_metadata().empty()
                                                 ? "empty"
                                                 : "not-empty";
                                         Buffer reply;
                                         reply.append(body);
                                         return reply;
                                     })
                    .has_value());

    GrpcBridge bridge(rpc);
    GrpcRequest request;
    request.path = "/bare.Bare/Once";
    request.message = "hi";
    const GrpcReply reply = bridge.call(request);
    ASSERT_EQ(reply.status, GrpcStatus::Ok);
    EXPECT_EQ(reply.message, "empty");
    EXPECT_TRUE(reply.metadata.empty());
}

}  // namespace
