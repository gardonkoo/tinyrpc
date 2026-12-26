#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/trace/w3c.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "tinyrpc/http2/internal/hpack.hpp"

#include "tinyrpc/expected.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/grpc_bridge.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include "collecting_exporter.hpp"

namespace {

using tinyrpc::codec::TraceId;
using tinyrpc::trace::current_parent;
using tinyrpc::trace::extract_traceparent;
using tinyrpc::trace::format_traceparent;
using tinyrpc::trace::inject_traceparent;
using tinyrpc::trace::parse_traceparent;
using tinyrpc::trace::ScopedTraceParent;
using tinyrpc::trace::TraceParent;

// 0a0b..19 and 0102030405060708: two ids whose byte order is visible in the text, so a
// reversed or little-endian encoder fails the literal comparison below instead of matching
// itself.
TraceParent sample_parent() {
    TraceParent parent;
    parent.trace_id = TraceId{0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11,
                              0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19};
    parent.span_id = 0x0102030405060708ULL;
    parent.sampled = true;
    return parent;
}

constexpr char SAMPLE_TEXT[] = "00-0a0b0c0d0e0f10111213141516171819-0102030405060708-01";

TEST(TraceParentTest, SpellsTheValueTheWayTheSpecificationDoes) {
    const std::string text = format_traceparent(sample_parent());
    EXPECT_EQ(text, SAMPLE_TEXT);
    EXPECT_EQ(text.size(), tinyrpc::trace::TRACEPARENT_SIZE);
}

TEST(TraceParentTest, RoundTripsItsOwnFormat) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const TraceParent original = sample_parent();
    const auto parsed = parse_traceparent(format_traceparent(original));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->trace_id, original.trace_id);
    EXPECT_EQ(parsed->span_id, original.span_id);
    EXPECT_EQ(parsed->sampled, original.sampled);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, ReadsTheSampledFlagFromBitZeroOnly) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    std::string text = SAMPLE_TEXT;
    text.replace(53, 2, "00");
    auto parsed = parse_traceparent(text);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_FALSE(parsed->sampled);
    // 03 has bit 0 set and an unknown bit above it: the sampled flag is all a version 0
    // receiver may read out of the field.
    text.replace(53, 2, "03");
    parsed = parse_traceparent(text);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->sampled);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, RefusesEveryShapeTheSpecificationRefuses) {
    const std::vector<std::string> refused = {
        // empty and truncated
        "",
        "00-0a0b0c0d0e0f10111213141516171819-0102030405060708",
        // uppercase hex: the specification allows lowercase only
        "00-0A0B0C0D0E0F10111213141516171819-0102030405060708-01",
        // a version of ff is forbidden outright
        "ff-0a0b0c0d0e0f10111213141516171819-0102030405060708-01",
        // separators that are not where they belong
        "00+0a0b0c0d0e0f10111213141516171819-0102030405060708-01",
        "00-0a0b0c0d0e0f10111213141516171819+0102030405060708-01",
        "00-0a0b0c0d0e0f10111213141516171819-0102030405060708+01",
        // an id of all zeros is "no id", not an id
        "00-00000000000000000000000000000000-0102030405060708-01",
        "00-0a0b0c0d0e0f10111213141516171819-0000000000000000-01",
        // a non hex digit in any field
        "00-0a0b0c0d0e0f1011121314151617181z-0102030405060708-01",
        "00-0a0b0c0d0e0f10111213141516171819-010203040506070g-01",
        "00-0a0b0c0d0e0f10111213141516171819-0102030405060708-0g",
        // version 0 with anything after the flags
        "00-0a0b0c0d0e0f10111213141516171819-0102030405060708-01-",
        "00-0a0b0c0d0e0f10111213141516171819-0102030405060708-01-extra",
        // a version that is a future one but forgets the separator before its own fields
        "01-0a0b0c0d0e0f10111213141516171819-0102030405060708-01extra-fields",
    };
    for (const std::string& text : refused) {
        EXPECT_FALSE(parse_traceparent(text).has_value()) << "accepted: " << text;
    }
}

TEST(TraceParentTest, AcceptsAFutureVersionOnItsFirstFourFields) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    // A receiver that does not know version 01 still joins the trace on the fields it does
    // know, which is the whole reason the version sits in front.
    const std::string text = "01-0a0b0c0d0e0f10111213141516171819-0102030405060708-01-future";
    const auto parsed = parse_traceparent(text);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->span_id, 0x0102030405060708ULL);
    EXPECT_TRUE(parsed->sampled);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, InjectsIntoAnHttp1HeaderList) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    std::vector<std::pair<std::string, std::string>> headers{{"x-other", "value"}};
    EXPECT_TRUE(inject_traceparent(headers, sample_parent()));
    ASSERT_EQ(headers.size(), 2U);
    EXPECT_EQ(headers.back().first, "traceparent");
    EXPECT_EQ(headers.back().second, SAMPLE_TEXT);
    // The value round trips through the header list the same way it does on its own.
    const auto parsed = extract_traceparent(headers);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->span_id, 0x0102030405060708ULL);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, InjectsIntoAnHttp2HeaderBlock) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    std::vector<tinyrpc::http2::HeaderField> headers;
    headers.push_back({":method", "POST"});
    EXPECT_TRUE(inject_traceparent(headers, sample_parent()));
    ASSERT_EQ(headers.size(), 2U);
    EXPECT_EQ(headers.back().name, "traceparent");
    EXPECT_EQ(headers.back().value, SAMPLE_TEXT);
    const auto parsed = extract_traceparent(headers);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->trace_id, sample_parent().trace_id);
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, FindsTheHeaderWhateverCaseThePeerWrote) {
    std::vector<std::pair<std::string, std::string>> headers{{"TraceParent", SAMPLE_TEXT}};
    EXPECT_TRUE(extract_traceparent(headers).has_value());
}

TEST(TraceParentTest, IgnoresAMalformedHeaderInsteadOfRefusingTheCall) {
    std::vector<std::pair<std::string, std::string>> headers{{"traceparent", "not-a-trace-parent"},
                                                             {"x-other", "value"}};
    EXPECT_FALSE(extract_traceparent(headers).has_value());
    // A list with neither header is the same answer: no context, no error.
    std::vector<std::pair<std::string, std::string>> empty{{"x-other", "value"}};
    EXPECT_FALSE(extract_traceparent(empty).has_value());
}

TEST(TraceParentTest, RefusesToInjectAParentWithoutIds) {
    std::vector<std::pair<std::string, std::string>> headers;
    TraceParent blank;
    EXPECT_FALSE(inject_traceparent(headers, blank));
    EXPECT_TRUE(headers.empty());

    TraceParent no_span = sample_parent();
    no_span.span_id = 0;
    EXPECT_FALSE(inject_traceparent(headers, no_span));
    EXPECT_TRUE(headers.empty());

    TraceParent no_trace = sample_parent();
    no_trace.trace_id = TraceId{};
    EXPECT_FALSE(inject_traceparent(headers, no_trace));
    EXPECT_TRUE(headers.empty());
}

TEST(TraceParentTest, CarriesTracestateVerbatim) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    TraceParent parent = sample_parent();
    parent.tracestate = "vendor=value,other=fresh";
    std::vector<std::pair<std::string, std::string>> headers;
    ASSERT_TRUE(inject_traceparent(headers, parent));
    ASSERT_EQ(headers.size(), 2U);
    // The parent comes first so a reader that stops at the first pair has the ids.
    EXPECT_EQ(headers[0].first, "traceparent");
    EXPECT_EQ(headers[1].first, "tracestate");
    EXPECT_EQ(headers[1].second, "vendor=value,other=fresh");

    const auto parsed = extract_traceparent(headers);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->tracestate, "vendor=value,other=fresh");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(TraceParentTest, DropsATracestateItCannotPutOnTheWire) {
    // 513 bytes is over the specification's ceiling, and a line break inside a header value
    // is a header injection rather than a state: neither is worth a refused call, so the
    // pair travels without it.
    TraceParent parent = sample_parent();
    parent.tracestate = std::string(tinyrpc::trace::TRACESTATE_MAX_SIZE + 1, 'a');
    std::vector<std::pair<std::string, std::string>> headers;
    ASSERT_TRUE(inject_traceparent(headers, parent));
    EXPECT_EQ(headers.size(), 1U);

    parent.tracestate = "vendor=value\r\nX-Injected: 1";
    headers.clear();
    ASSERT_TRUE(inject_traceparent(headers, parent));
    EXPECT_EQ(headers.size(), 1U);
}

TEST(TraceParentTest, RefusesADuplicateSourceOfContext) {
    // A proxy that appends instead of replacing produces two, and joining a trace on a guess
    // is worse than not joining it.
    std::vector<std::pair<std::string, std::string>> two_parents{{"traceparent", SAMPLE_TEXT},
                                                                 {"traceparent", SAMPLE_TEXT}};
    EXPECT_FALSE(extract_traceparent(two_parents).has_value());

    std::vector<std::pair<std::string, std::string>> two_states{
        {"traceparent", SAMPLE_TEXT}, {"tracestate", "a=1"}, {"tracestate", "b=2"}};
    EXPECT_FALSE(extract_traceparent(two_states).has_value());
}

TEST(TraceContextScopeTest, MakesTheParentAmbientAndRestoresWhatWasThere) {
    EXPECT_EQ(current_parent(), nullptr);

    const TraceParent outer = sample_parent();
    {
        ScopedTraceParent scope{outer};
        ASSERT_NE(current_parent(), nullptr);
        EXPECT_EQ(current_parent()->span_id, outer.span_id);

        TraceParent inner = sample_parent();
        inner.span_id = 0x1112131415161718ULL;
        {
            ScopedTraceParent nested{inner};
            ASSERT_NE(current_parent(), nullptr);
            EXPECT_EQ(current_parent()->span_id, inner.span_id);
        }
        // The inner scope restores the outer one rather than clearing it: a handler that
        // fans out to two services keeps its own context in between.
        ASSERT_NE(current_parent(), nullptr);
        EXPECT_EQ(current_parent()->span_id, outer.span_id);
    }
    EXPECT_EQ(current_parent(), nullptr);
}

// A caller from another implementation sends no binary metadata block, so the pair in the
// headers is the only place its trace exists. The endpoint has to read it there and hand the
// ids on as the call's own, or a gateway in front of this server erases every trace that
// crosses it.
TEST(TraceParentBridgeTest, AdoptsTheCallersTraceAndParent) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    tinyrpc::rpc::RpcServer::Options options;
    options.exporter = spans;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    tinyrpc::rpc::RpcServer rpc(reactor, options);

    TraceId seen_trace{};
    std::uint64_t seen_span = 0;
    bool saw_pair_as_metadata = false;
    ASSERT_TRUE(
        rpc.register_service(
               "tracetest.Hop",
               [&seen_trace, &seen_span, &saw_pair_as_metadata](
                   std::string_view, tinyrpc::BufferView) -> tinyrpc::Expected<tinyrpc::Buffer> {
                   const tinyrpc::rpc::CallContext* call = tinyrpc::rpc::current_call();
                   if (call != nullptr) {
                       seen_trace = call->metadata.trace_id.value_or(TraceId{});
                       seen_span = call->metadata.span_id.value_or(0);
                       saw_pair_as_metadata = !call->peer_metadata().get("traceparent").empty();
                   }
                   return tinyrpc::Buffer{};
               })
            .has_value());

    tinyrpc::rpc::GrpcBridge bridge(rpc);
    tinyrpc::http2::GrpcRequest request;
    request.path = "/tracetest.Hop/Once";
    request.message = "ping";
    const TraceParent parent = sample_parent();
    request.metadata.push_back(
        tinyrpc::http2::HeaderField{"traceparent", format_traceparent(parent)});

    const tinyrpc::http2::GrpcReply reply = bridge.call(request);
    ASSERT_EQ(reply.status, tinyrpc::http2::GrpcStatus::Ok);

    ASSERT_TRUE(spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> records = spans->snapshot();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].trace_id, parent.trace_id);
    // The caller's span is the parent of this hop's span, and its own id is minted here.
    EXPECT_EQ(records[0].parent_span_id, parent.span_id);
    EXPECT_NE(records[0].span_id, parent.span_id);
    // What the handler read is what was exported, so a handler that forwards the call
    // forwards the ids the record names.
    EXPECT_EQ(records[0].span_id, seen_span);
    EXPECT_EQ(seen_trace, parent.trace_id);
    // The pair is consumed by the endpoint rather than exposed as a peer header: it is a
    // transport fact the call context already carries.
    EXPECT_FALSE(saw_pair_as_metadata);
}

TEST(TraceParentBridgeTest, ServesTheCallUnderAFreshTraceWhenTheHeaderMakesNoSense) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto spans = std::make_shared<tinyrpc::testing::CollectingExporter>();
    tinyrpc::rpc::RpcServer::Options options;
    options.exporter = spans;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    tinyrpc::rpc::RpcServer rpc(reactor, options);
    ASSERT_TRUE(rpc.register_service("tracetest.Hop",
                                     [](std::string_view,
                                        tinyrpc::BufferView) -> tinyrpc::Expected<tinyrpc::Buffer> {
                                         return tinyrpc::Buffer{};
                                     })
                    .has_value());

    tinyrpc::rpc::GrpcBridge bridge(rpc);
    tinyrpc::http2::GrpcRequest request;
    request.path = "/tracetest.Hop/Once";
    request.message = "ping";
    request.metadata.push_back(tinyrpc::http2::HeaderField{"traceparent", "not-a-trace-parent"});

    // A header that does not parse costs the trace and not the call.
    EXPECT_EQ(bridge.call(request).status, tinyrpc::http2::GrpcStatus::Ok);
    ASSERT_TRUE(spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> records = spans->snapshot();
    ASSERT_EQ(records.size(), 1U);
    EXPECT_NE(records[0].trace_id, TraceId{});
    EXPECT_EQ(records[0].parent_span_id, 0U) << "nothing called this hop, so it is a root";
}

}  // namespace
