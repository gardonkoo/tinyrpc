#include "tinyrpc/trace/context.hpp"
#include "tinyrpc/trace/w3c.hpp"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

#include "tinyrpc/http2/internal/hpack.hpp"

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
    const TraceParent original = sample_parent();
    const auto parsed = parse_traceparent(format_traceparent(original));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->trace_id, original.trace_id);
    EXPECT_EQ(parsed->span_id, original.span_id);
    EXPECT_EQ(parsed->sampled, original.sampled);
}

TEST(TraceParentTest, ReadsTheSampledFlagFromBitZeroOnly) {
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
    // A receiver that does not know version 01 still joins the trace on the fields it does
    // know, which is the whole reason the version sits in front.
    const std::string text = "01-0a0b0c0d0e0f10111213141516171819-0102030405060708-01-future";
    const auto parsed = parse_traceparent(text);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->span_id, 0x0102030405060708ULL);
    EXPECT_TRUE(parsed->sampled);
}

TEST(TraceParentTest, InjectsIntoAnHttp1HeaderList) {
    std::vector<std::pair<std::string, std::string>> headers{{"x-other", "value"}};
    EXPECT_TRUE(inject_traceparent(headers, sample_parent()));
    ASSERT_EQ(headers.size(), 2U);
    EXPECT_EQ(headers.back().first, "traceparent");
    EXPECT_EQ(headers.back().second, SAMPLE_TEXT);
    // The value round trips through the header list the same way it does on its own.
    const auto parsed = extract_traceparent(headers);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->span_id, 0x0102030405060708ULL);
}

TEST(TraceParentTest, InjectsIntoAnHttp2HeaderBlock) {
    std::vector<tinyrpc::http2::HeaderField> headers;
    headers.push_back({":method", "POST"});
    EXPECT_TRUE(inject_traceparent(headers, sample_parent()));
    ASSERT_EQ(headers.size(), 2U);
    EXPECT_EQ(headers.back().name, "traceparent");
    EXPECT_EQ(headers.back().value, SAMPLE_TEXT);
    const auto parsed = extract_traceparent(headers);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->trace_id, sample_parent().trace_id);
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

}  // namespace
