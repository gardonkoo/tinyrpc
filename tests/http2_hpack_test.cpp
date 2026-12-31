// HPACK: the decoder against the request sequences in RFC 7541 Appendix C, and the encoder
// against the decoder. The Huffman vectors are the interesting part -- gRPC clients huffman
// code their headers, so a table with one wrong entry would only show up against grpcurl.
#include "tinyrpc/http2/internal/hpack.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::http2::HeaderField;
using ::tinyrpc::http2::internal::HpackDecoder;
using ::tinyrpc::http2::internal::HpackEncoder;
using ::tinyrpc::http2::internal::STATIC_TABLE;
using tinyrpc::http2::internal::detail::static_index_for;
using tinyrpc::http2::internal::detail::static_index_for_name;

using Fields = std::vector<std::pair<std::string, std::string>>;

// RFC 7541 prints its examples as hex; the tests keep them that way so a reader can compare
// a line of the test with a line of the spec.
std::string hex(std::string_view text) {
    auto nibble = [](char digit) -> unsigned {
        if (digit >= '0' && digit <= '9') {
            return static_cast<unsigned>(digit - '0');
        }
        if (digit >= 'a' && digit <= 'f') {
            return static_cast<unsigned>(digit - 'a' + 10);
        }
        if (digit >= 'A' && digit <= 'F') {
            return static_cast<unsigned>(digit - 'A' + 10);
        }
        return 0;
    };
    std::string out;
    out.reserve(text.size() / 2);
    for (std::size_t index = 0; index + 1 < text.size(); index += 2) {
        const unsigned high = nibble(text[index]);
        const unsigned low = nibble(text[index + 1]);
        out.push_back(static_cast<char>((high << 4U) | low));
    }
    return out;
}

Fields as_pairs(const std::vector<HeaderField>& fields) {
    Fields pairs;
    pairs.reserve(fields.size());
    for (const HeaderField& field : fields) {
        pairs.emplace_back(field.name, field.value);
    }
    return pairs;
}

Fields decode_ok(::tinyrpc::http2::internal::HpackDecoder& decoder, std::string_view block) {
    const auto decoded = decoder.decode(BufferView(block));
    EXPECT_TRUE(decoded.has_value()) << "block did not decode";
    if (!decoded.has_value()) {
        return Fields{};
    }
    return as_pairs(decoded.value());
}

TEST(Http2HpackTest, DecodesALiteralFieldWithANewName) {
    // C.2.1: one field, sent as literal with incremental indexing.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields =
        decode_ok(decoder, hex("400a637573746f6d2d6b65790d637573746f6d2d686561646572"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "custom-key");
    EXPECT_EQ(fields[0].second, "custom-header");
    EXPECT_EQ(decoder.table_entry_count(), 1U);
    EXPECT_EQ(decoder.table_size(), 55U) << "32 bytes of overhead on top of name and value";
}

TEST(Http2HpackTest, ReachesTheDynamicTableByIndex) {
    // C.2.1 then C.2.2, where the second request names index 62 only.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    (void)decode_ok(decoder, hex("400a637573746f6d2d6b65790d637573746f6d2d686561646572"));
    const Fields fields = decode_ok(decoder, hex("be"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "custom-key");
    EXPECT_EQ(fields[0].second, "custom-header");

    // C.2.3 sends the same literal again: the table holds both copies, newest first.
    (void)decode_ok(decoder, hex("400a637573746f6d2d6b65790d637573746f6d2d686561646572"));
    EXPECT_EQ(decoder.table_entry_count(), 2U);
}

TEST(Http2HpackTest, DecodesARequestLineFromTheStaticTable) {
    // C.3.1: three indexed fields and one literal with an indexed name.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("828684410f7777772e6578616d706c652e636f6d"));
    const Fields expected{
        {":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}};
    EXPECT_EQ(fields, expected);
    EXPECT_EQ(decoder.table_size(), 57U);
}

TEST(Http2HpackTest, ReusesTheAuthorityThroughADynamicIndex) {
    // C.3.2 and C.3.3 in sequence: `be` and `bf` are dynamic entries inserted by the
    // requests before them, so the indices only line up if the table order is right.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    (void)decode_ok(decoder, hex("828684410f7777772e6578616d706c652e636f6d"));

    const Fields second = decode_ok(decoder, hex("828684be58086e6f2d6361636865"));
    const Fields expected_second{{":method", "GET"},
                                 {":scheme", "http"},
                                 {":path", "/"},
                                 {":authority", "www.example.com"},
                                 {"cache-control", "no-cache"}};
    EXPECT_EQ(second, expected_second);

    const Fields third =
        decode_ok(decoder, hex("828785bf400a637573746f6d2d6b65790c637573746f6d2d76616c7565"));
    const Fields expected_third{{":method", "GET"},
                                {":scheme", "https"},
                                {":path", "/index.html"},
                                {":authority", "www.example.com"},
                                {"custom-key", "custom-value"}};
    EXPECT_EQ(third, expected_third);
}

TEST(Http2HpackTest, DecodesHuffmanCodedValues) {
    // C.4.1: the same request line, with the authority huffman coded.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("828684418cf1e3c2e5f23a6ba0ab90f4ff"));
    ASSERT_EQ(fields.size(), 4U);
    EXPECT_EQ(fields[3].first, ":authority");
    EXPECT_EQ(fields[3].second, "www.example.com");
}

TEST(Http2HpackTest, RefusesHuffmanPaddingThatIsNotAllOnes) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    // The C.4.1 value with its last byte disturbed: the padding bits stop being ones.
    const auto decoded = decoder.decode(BufferView(hex("418cf1e3c2e5f23a6ba0ab90f4fe")));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);
}

TEST(Http2HpackTest, RefusesAHuffmanRunThatEndsInsideACode) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    // One byte of ones is a prefix of no symbol and leaves more than seven bits pending,
    // which is more padding than the format allows.
    const auto decoded = decoder.decode(BufferView(hex("4181ff")));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);
}

TEST(Http2HpackTest, RefusesAnIndexTheTableDoesNotHold) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const auto decoded = decoder.decode(BufferView(hex("be")));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);

    const auto zero = decoder.decode(BufferView(hex("80")));
    ASSERT_FALSE(zero.has_value()) << "index 0 is not a table entry";
}

TEST(Http2HpackTest, ATableSizeUpdateOfZeroEmptiesTheTable) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    (void)decode_ok(decoder, hex("400a637573746f6d2d6b65790d637573746f6d2d686561646572"));
    ASSERT_EQ(decoder.table_entry_count(), 1U);
    const auto emptied = decoder.decode(BufferView(hex("20")));
    ASSERT_TRUE(emptied.has_value());
    EXPECT_EQ(decoder.table_entry_count(), 0U);
    EXPECT_EQ(decoder.max_table_size(), 0U);
    const auto afterwards = decoder.decode(BufferView(hex("be")));
    ASSERT_FALSE(afterwards.has_value()) << "the entry is gone, so is its index";
}

TEST(Http2HpackTest, RefusesATableSizeUpdateAboveWhatThePeerAllows) {
    ::tinyrpc::http2::internal::HpackDecoder decoder(4096);
    const auto decoded = decoder.decode(BufferView(hex("3fe13f")));
    ASSERT_FALSE(decoded.has_value()) << "8192 is above the 4096 this decoder honours";
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);
}

TEST(Http2HpackTest, RefusesAFieldListLongerThanTheBudget) {
    ::tinyrpc::http2::internal::HpackEncoder encoder;
    Fields many;
    for (int index = 0; index < 70; ++index) {
        many.emplace_back("x-pad", std::to_string(index));
    }
    const std::string block = encoder.encode(many);
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const auto decoded = decoder.decode(BufferView(block));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::LIMIT_EXCEEDED);

    // The same fields split into two blocks are fine: the budget is per header list.
    const std::string small = encoder.encode(Fields{{"x-pad", "1"}});
    EXPECT_TRUE(decoder.decode(BufferView(small)).has_value());
}

TEST(Http2HpackTest, KeepsTheDynamicTableUnderItsBudget) {
    ::tinyrpc::http2::internal::HpackDecoder decoder(256);
    for (int index = 0; index < 40; ++index) {
        // A literal with incremental indexing of a field the table will have to hold, so it
        // fills up and starts evicting.
        std::string block("\x40", 1);
        tinyrpc::http2::internal::detail::encode_string(block, "x-table");
        tinyrpc::http2::internal::detail::encode_string(
            block, std::string(20, 'v') + std::to_string(index));
        const auto decoded = decoder.decode(BufferView(block));
        ASSERT_TRUE(decoded.has_value());
        EXPECT_LE(decoder.table_size(), decoder.max_table_size());
    }
    EXPECT_GT(decoder.table_entry_count(), 0U);
    EXPECT_LT(decoder.table_entry_count(), 40U) << "entries must have been evicted";
}

TEST(Http2HpackTest, EncoderIndexesAPairTheStaticTableHolds) {
    ::tinyrpc::http2::internal::HpackEncoder encoder;
    const std::string block = encoder.encode(Fields{{":status", "200"}});
    ASSERT_EQ(block.size(), 1U);
    EXPECT_EQ(static_cast<std::uint8_t>(block[0]), 0x88U);

    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, block);
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, ":status");
    EXPECT_EQ(fields[0].second, "200");
}

TEST(Http2HpackTest, EncoderRoundTripsFieldsTheStaticTableDoesNotHold) {
    const Fields original{
        {":status", "200"},
        {"content-type", "application/grpc"},
        {"grpc-status", "0"},
        {"grpc-message", "everything is fine"},
        {"x-tinyrpc-trace", "0123456789abcdef"},
    };
    ::tinyrpc::http2::internal::HpackEncoder encoder;
    const std::string block = encoder.encode(original);
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    EXPECT_EQ(decode_ok(decoder, block), original);
}

TEST(Http2HpackTest, StaticTableLookups) {
    EXPECT_EQ(static_index_for_name("content-type").value(), 31U);
    EXPECT_EQ(static_index_for(":status", "200").value(), 8U);
    EXPECT_EQ(static_index_for_name("x-not-in-the-table").error(), ErrorCode::NOT_FOUND);
    EXPECT_EQ(static_index_for(":status", "299").error(), ErrorCode::NOT_FOUND);
    EXPECT_EQ(::tinyrpc::http2::internal::STATIC_TABLE.size(), 61U);
}

TEST(Http2HpackTest, EncoderSpillsTheLengthIntoContinuationBytes) {
    // A value longer than 127 bytes does not fit the seven bit length prefix, so it has to
    // be written as an integer with continuation bytes. A decoder that only reads the first
    // byte would cut the value short, which is why the round trip is the check.
    const Fields original{{"x-long", std::string(200, 'y')}};
    const ::tinyrpc::http2::internal::HpackEncoder encoder;
    const std::string block = encoder.encode(original);
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    EXPECT_EQ(decode_ok(decoder, block), original);
}

TEST(Http2HpackTest, RefusesALiteralThatStopsInsideItsString) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    // Literal with incremental indexing, name length five, then two bytes of name.
    const auto decoded = decoder.decode(BufferView(hex("40056162")));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);
}

TEST(Http2HpackTest, RefusesAnIntegerTooLongToBeAValue) {
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    // A table size update of thirty one with six continuation bytes: the format allows it in
    // theory, but the value would not fit the field that holds it, so it is refused rather
    // than wrapped into something small and plausible.
    const auto decoded = decoder.decode(BufferView(hex("3f808080808080")));
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error(), ErrorCode::HTTP2_COMPRESSION_ERROR);
}
TEST(Http2HpackTest, DecodesTheUserAgentGrpcGoSendsOnItsFirstRequest) {
    // grpc-go 1.61 (behind grpcurl 1.9.3) indexes `user-agent` -- static table entry 58 --
    // so the field starts with 0x7a: literal with incremental indexing, six bit name index
    // 58. Classifying that byte by bit 5 alone reads it as a resize to 26 and the remainder
    // of the block desynchronises, which is the GOAWAY COMPRESSION_ERROR grpcurl reports.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("7a0e677270632d676f2f312e36312e30"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "user-agent");
    EXPECT_EQ(fields[0].second, "grpc-go/1.61.0");
    EXPECT_EQ(decoder.max_table_size(), 4096U) << "the field must not resize the table";
    EXPECT_EQ(decoder.table_entry_count(), 1U) << "incremental indexing still adds the entry";
}

TEST(Http2HpackTest, DecodesALiteralWithoutIndexingWhenTheNameIndexExceedsThirtyOne) {
    // The four bit prefix carries at most fifteen, so index 58 spills into one continuation
    // byte (0x2b = 43, and 15 + 43 = 58) before the value string starts.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("0f2b0e677270632d676f2f312e36312e30"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "user-agent");
    EXPECT_EQ(fields[0].second, "grpc-go/1.61.0");
    EXPECT_EQ(decoder.table_entry_count(), 0U) << "no indexing means no dynamic entry";
}

TEST(Http2HpackTest, DecodesALiteralThatMustNeverBeIndexedAboveThirtyOne) {
    // Same name index as the previous case, but with the never indexed prefix: a proxy that
    // forwards an authorization header this way must not see it land in the dynamic table.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("1f2b0e677270632d676f2f312e36312e30"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "user-agent");
    EXPECT_EQ(fields[0].second, "grpc-go/1.61.0");
    EXPECT_EQ(decoder.table_entry_count(), 0U);
}

TEST(Http2HpackTest, StillReadsTheDynamicTableSizeUpdatePrefix) {
    // 0x20 is the size update prefix: 0x3f 0x45 encodes 31 + 69 = 100. The indexed field
    // that follows it proves the decoder consumed exactly the two update bytes.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    const Fields fields = decode_ok(decoder, hex("3f45ba"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "user-agent");
    EXPECT_TRUE(fields[0].second.empty());
    EXPECT_EQ(decoder.max_table_size(), 100U);
}

TEST(Http2HpackTest, ResetForgetsTheTableAndTheSizeTheLastPeerChose) {
    // The ceiling a header block names outlives the block: over a connection that lowered it to
    // zero, a peer announcing the 4096 its own connection allows is an error. Reset is what a
    // reconnecting client calls, so the number has to come back with it.
    ::tinyrpc::http2::internal::HpackDecoder decoder;
    (void)decode_ok(decoder, hex("400a637573746f6d2d6b65790d637573746f6d2d686561646572"));
    ASSERT_EQ(decoder.table_entry_count(), 1U);
    const auto lowered = decoder.decode(BufferView(hex("20")));
    ASSERT_TRUE(lowered.has_value());
    ASSERT_EQ(decoder.max_table_size(), 0U);

    decoder.reset();
    EXPECT_EQ(decoder.max_table_size(), 4096U) << "the budget the constructor was given";
    EXPECT_EQ(decoder.table_entry_count(), 0U) << "no peer will reference the old entries";
    EXPECT_EQ(decoder.table_size(), 0U);

    // 0x3f 0xe1 0x1f is 31 + 97 + 31 * 128: a size update of 4096.
    const Fields fields = decode_ok(decoder, hex("3fe11fba"));
    ASSERT_EQ(fields.size(), 1U);
    EXPECT_EQ(fields[0].first, "user-agent");
    EXPECT_EQ(decoder.max_table_size(), 4096U);
}

}  // namespace
