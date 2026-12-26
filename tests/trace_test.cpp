#include "tinyrpc/trace/span.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/trace/exporter.hpp"
#include "tinyrpc/trace/sampler.hpp"

namespace {

using tinyrpc::codec::RpcStatus;
using tinyrpc::codec::TraceId;
using tinyrpc::trace::AlwaysOnSampler;
using tinyrpc::trace::NeverSampleSampler;
using tinyrpc::trace::RatioSampler;
using tinyrpc::trace::Span;

TraceId id_with_first_byte(std::uint8_t value) {
    TraceId id{};
    id[0] = value;
    return id;
}

// Counts how many ids survive each sampler, so the ratio cases can assert on a
// population instead of on one hand picked id.
std::size_t sampled_count(const tinyrpc::trace::Sampler& sampler, std::size_t ids) {
    std::size_t sampled = 0;
    for (std::size_t index = 0; index < ids; ++index) {
        TraceId id{};
        id[0] = static_cast<std::uint8_t>(index & 0xFFU);
        id[1] = static_cast<std::uint8_t>((index >> 8) & 0xFFU);
        id[2] = 0xA5;
        if (sampler.should_sample(id)) {
            ++sampled;
        }
    }
    return sampled;
}

TEST(TraceSamplerTest, AlwaysOnAndNeverSampleAnswerFromTheType) {
    const AlwaysOnSampler always_on;
    const NeverSampleSampler never;
    const TraceId id = id_with_first_byte(0x01);
    EXPECT_TRUE(always_on.should_sample(id));
    EXPECT_FALSE(never.should_sample(id));
    // The verdict cannot depend on the id, or "always" would not mean anything.
    EXPECT_TRUE(always_on.should_sample(TraceId{}));
    EXPECT_FALSE(never.should_sample(TraceId{}));
}

// The same trace id has to get the same answer on every hop, otherwise a trace is
// half sampled: this is the property the whole design rests on.
TEST(TraceSamplerTest, RatioSamplerKeepsOneVerdictPerTraceId) {
    const RatioSampler half(0.5);
    for (std::uint32_t index = 1; index <= 64; ++index) {
        const TraceId id = id_with_first_byte(static_cast<std::uint8_t>(index));
        const bool first = half.should_sample(id);
        EXPECT_EQ(first, half.should_sample(id));
        EXPECT_EQ(first, half.should_sample(id));
    }
}

TEST(TraceSamplerTest, RatioSamplerKeepsRoughlyItsShare) {
    constexpr std::size_t kIds = 4000;
    const RatioSampler quarter(0.25);
    const RatioSampler off(0.0);
    const RatioSampler on(1.0);
    EXPECT_EQ(sampled_count(off, kIds), 0U);
    EXPECT_EQ(sampled_count(on, kIds), kIds);
    // A fixed hash means this is one number rather than a flaky band; the bounds are
    // wide enough that a different hash function still passes.
    const std::size_t sampled = sampled_count(quarter, kIds);
    EXPECT_GT(sampled, kIds / 8);
    EXPECT_LT(sampled, kIds * 3 / 8);
}

TEST(TraceSpanTest, RecordsTheIdsTheOutcomeAndTheTime) {
    const TraceId id = id_with_first_byte(0x7F);
    const Span span(id, 0x1234, 0xBEEF, true);
    ASSERT_TRUE(span.active());
    ASSERT_TRUE(span.sampled());
    const tinyrpc::trace::SpanRecord record = span.record("Echo", "Call", RpcStatus::OK);
    EXPECT_EQ(record.trace_id, id);
    EXPECT_EQ(record.span_id, 0x1234U);
    EXPECT_EQ(record.parent_span_id, 0xBEEFU) << "the parent is part of the record";
    EXPECT_EQ(record.service, "Echo");
    EXPECT_EQ(record.method, "Call");
    EXPECT_EQ(record.status, RpcStatus::OK);
    EXPECT_EQ(record.kind, tinyrpc::trace::SpanKind::SERVER);
    EXPECT_GT(record.start_unix_ns, 0U);
}

TEST(TraceSpanTest, RecordsWhichSideOfTheCallItCameFrom) {
    const Span span(id_with_first_byte(0x03), 0x11, 0, true);
    EXPECT_EQ(span.record("Echo", "Call", RpcStatus::OK, tinyrpc::trace::SpanKind::CLIENT).kind,
              tinyrpc::trace::SpanKind::CLIENT);
    EXPECT_EQ(span.record("Echo", "Call", RpcStatus::OK, tinyrpc::trace::SpanKind::SERVER).kind,
              tinyrpc::trace::SpanKind::SERVER);
}

TEST(TraceSpanTest, ASpanTheSamplerDroppedStillCarriesItsIds) {
    const TraceId id = id_with_first_byte(0x02);
    const Span span(id, 0x09, 0, false);
    EXPECT_TRUE(span.active());
    EXPECT_FALSE(span.sampled());
    // The ids are what the next hop bases its own verdict on, so they survive the
    // dropped verdict.
    EXPECT_EQ(span.trace_id(), id);
    EXPECT_EQ(span.span_id(), 0x09U);
    EXPECT_EQ(span.parent_span_id(), 0U) << "a call that starts a trace has no parent";
}

TEST(TraceSpanTest, ADefaultSpanIsInactive) {
    const Span span;
    EXPECT_FALSE(span.active());
    EXPECT_FALSE(span.sampled());
}

TEST(TraceSpanTest, MintsNonZeroDistinctIds) {
    const TraceId first = tinyrpc::trace::new_trace_id();
    const TraceId second = tinyrpc::trace::new_trace_id();
    EXPECT_NE(first, second);
    EXPECT_NE(first, TraceId{});
    EXPECT_NE(tinyrpc::trace::new_span_id(), 0U);
}

TEST(TraceExporterTest, LineExporterWritesOneLinePerSpan) {
    std::ostringstream out;
    tinyrpc::trace::LineExporter exporter(out);

    tinyrpc::trace::SpanRecord record;
    record.trace_id = id_with_first_byte(0x7F);
    record.span_id = 0x99;
    record.service = "Echo";
    record.method = "Call";
    record.start_unix_ns = 1'700'000'000'000'000'000ULL;
    record.duration_ns = 42;
    record.status = RpcStatus::DEADLINE_EXCEEDED;
    record.kind = tinyrpc::trace::SpanKind::CLIENT;

    exporter.export_span(record);
    exporter.export_span(record);
    EXPECT_EQ(exporter.exported_count(), 2U);

    const std::string text = out.str();
    EXPECT_EQ(std::count(text.begin(), text.end(), '\n'), 2);
    // 16 bytes hex encoded: the first byte is 0x7F, the rest of the id is zero.
    // Built from the width rather than typed out, so a miscounted literal cannot pass
    // for a bug in the exporter.
    std::string expected_trace = "trace=7f";
    expected_trace.append(2 * (tinyrpc::RPC_TRACE_ID_SIZE - 1), '0');
    EXPECT_NE(text.find(expected_trace), std::string::npos) << text;
    EXPECT_NE(text.find("span=0000000000000099"), std::string::npos) << text;
    EXPECT_NE(text.find("service=Echo method=Call"), std::string::npos) << text;
    EXPECT_NE(text.find("status=deadline_exceeded"), std::string::npos) << text;
    EXPECT_NE(text.find("kind=client"), std::string::npos) << text;
    EXPECT_NE(text.find("duration_ns=42"), std::string::npos) << text;
    // A record whose peer is unknown does not get one invented.
    EXPECT_EQ(text.find("peer="), std::string::npos) << text;

    // The peer a client span names is printed next to the kind it explains.
    record.peer = "echo-a";
    exporter.export_span(record);
    const std::string with_peer = out.str();
    EXPECT_NE(with_peer.find("kind=client peer=echo-a"), std::string::npos) << with_peer;
}

}  // namespace
