#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/body.hpp"
#include "tinyrpc/util/buffer.hpp"

#include <gtest/gtest.h>
#include <cstddef>
#include <string>
#include <string_view>

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::http::BodyLimits;
using tinyrpc::http::BodyReader;
using tinyrpc::http::BodyWriter;
using tinyrpc::http::FramingPolicy;
using tinyrpc::http::HttpTrailerList;

// The seam has one job: turn whatever the head declared into payload bytes, without
// reading one byte past the body and without consuming one byte it has not decoded. Both
// halves matter -- the bytes after a body are the next message, and a seam that swallows
// them turns a pipelined client into a protocol error.
TEST(HttpBodyTest, NamesEveryFramingTheSeamKnows) {
    EXPECT_EQ(tinyrpc::http::to_string(FramingPolicy::CONTENT_LENGTH), "content-length");
    EXPECT_EQ(tinyrpc::http::to_string(FramingPolicy::CHUNKED), "chunked");
    EXPECT_EQ(tinyrpc::http::to_string(FramingPolicy::CLOSE_DELIMITED), "close-delimited");
    EXPECT_EQ(tinyrpc::http::to_string(FramingPolicy::BODYLESS), "bodyless");
    EXPECT_EQ(tinyrpc::http::to_string(FramingPolicy::UPGRADE), "upgrade");
}

// A bodyless message ends before it starts, and the buffer keeps every byte it held: those
// bytes are the next request on a pipelined connection.
TEST(HttpBodyTest, BodylessEndsAtOnceAndConsumesNothing) {
    Buffer source;
    source.append(std::string_view{"GET /next HTTP/1.1\r\n"});
    BodyReader reader{FramingPolicy::BODYLESS};

    const auto chunk = reader.next(source);
    ASSERT_TRUE(chunk.has_value());
    EXPECT_TRUE(chunk.value().end);
    EXPECT_TRUE(chunk.value().data.empty());
    EXPECT_TRUE(reader.ended());
    EXPECT_EQ(source.size(), std::string_view{"GET /next HTTP/1.1\r\n"}.size());

    // Asking again is not an error: a caller that loops until it sees `end` gets one.
    const auto again = reader.next(source);
    ASSERT_TRUE(again.has_value());
    EXPECT_TRUE(again.value().end);
}

TEST(HttpBodyTest, ContentLengthSlicesWhatIsBuffered) {
    Buffer source;
    source.append(std::string_view{"he"});
    BodyReader reader{FramingPolicy::CONTENT_LENGTH, 5};

    auto first = reader.next(source);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first.value().data, "he");
    EXPECT_FALSE(first.value().end);
    EXPECT_EQ(source.size(), 0U);

    // Only a prefix of what is still owed: the caller reads more.
    const auto waiting = reader.next(source);
    ASSERT_FALSE(waiting.has_value());
    EXPECT_EQ(waiting.error(), ErrorCode::TRUNCATED);

    source.append(std::string_view{"llo!"});
    auto second = reader.next(source);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second.value().data, "llo");
    EXPECT_TRUE(second.value().end);
    EXPECT_TRUE(reader.ended());
    EXPECT_EQ(reader.body_bytes(), 5U);
    // The fourth byte stays in the buffer: it belongs to whatever comes next.
    EXPECT_EQ(source.size(), 1U);

    Buffer next_request;
    next_request.append(source.as_string_view());
    EXPECT_EQ(next_request.as_string_view(), "!");
}

TEST(HttpBodyTest, ContentLengthOfZeroEndsWithoutBytes) {
    Buffer source;
    BodyReader reader{FramingPolicy::CONTENT_LENGTH, 0};
    const auto chunk = reader.next(source);
    ASSERT_TRUE(chunk.has_value());
    EXPECT_TRUE(chunk.value().end);
    EXPECT_TRUE(chunk.value().data.empty());
}

TEST(HttpBodyTest, ContentLengthRefusesABodyLargerThanTheLimit) {
    Buffer source;
    source.append(std::string_view{"0123456789"});
    BodyLimits limits;
    limits.max_body_size = 4;
    BodyReader reader{FramingPolicy::CONTENT_LENGTH, 10, limits};

    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_BODY_TOO_LARGE);
}

TEST(HttpBodyTest, ChunkedDecodesExtensionsAndLeavesTheNextMessageBuffered) {
    Buffer source;
    source.append(std::string_view{"5;name=value\r\nhello\r\n0\r\n\r\nGET /next HTTP/1.1\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED};

    auto first = reader.next(source);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first.value().data, "hello");
    EXPECT_FALSE(first.value().end);

    auto last = reader.next(source);
    ASSERT_TRUE(last.has_value());
    EXPECT_TRUE(last.value().end);
    EXPECT_TRUE(last.value().data.empty());
    EXPECT_TRUE(reader.ended());
    EXPECT_TRUE(reader.trailers().empty());
    // The pipelined request is untouched.
    EXPECT_EQ(source.as_string_view(), "GET /next HTTP/1.1\r\n");
}

// A chunked body arrives the way a socket delivers it: in whatever slices the network
// chose, including one byte at a time. No slice boundary may change the decoded bytes.
TEST(HttpBodyTest, ChunkedDecodesAcrossArbitrarySliceBoundaries) {
    const std::string wire = "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n";
    for (std::size_t slice = 1; slice <= wire.size(); ++slice) {
        Buffer source;
        BodyReader reader{FramingPolicy::CHUNKED};
        std::string decoded;
        bool ended = false;
        for (std::size_t cursor = 0; cursor < wire.size() && !ended;) {
            const std::size_t take = wire.size() - cursor < slice ? wire.size() - cursor : slice;
            source.append(std::string_view{wire}.substr(cursor, take));
            cursor += take;
            for (;;) {
                const auto chunk = reader.next(source);
                if (!chunk.has_value()) {
                    EXPECT_EQ(chunk.error(), ErrorCode::TRUNCATED);
                    break;
                }
                decoded.append(chunk.value().data.data(), chunk.value().data.size());
                if (chunk.value().end) {
                    ended = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(ended) << "slice " << slice;
        EXPECT_EQ(decoded, "abcde") << "slice " << slice;
        EXPECT_EQ(source.size(), 0U) << "slice " << slice;
    }
}

TEST(HttpBodyTest, ChunkedKeepsTrailersInsteadOfDroppingThem) {
    Buffer source;
    source.append(std::string_view{"1\r\nx\r\n0\r\nChecksum: 42\r\nTrailer-Two:\t v \r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED};

    auto chunk = reader.next(source);
    ASSERT_TRUE(chunk.has_value());
    auto last = reader.next(source);
    ASSERT_TRUE(last.has_value());
    EXPECT_TRUE(last.value().end);
    ASSERT_EQ(reader.trailers().size(), 2U);
    EXPECT_EQ(reader.trailers()[0].first, "Checksum");
    EXPECT_EQ(reader.trailers()[0].second, "42");
    EXPECT_EQ(reader.trailers()[1].first, "Trailer-Two");
    EXPECT_EQ(reader.trailers()[1].second, "v");
    EXPECT_EQ(source.size(), 0U);
}

TEST(HttpBodyTest, ChunkedRejectsAMalformedSizeLine) {
    Buffer source;
    source.append(std::string_view{"zz\r\nabc\r\n0\r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_MALFORMED_REQUEST);
}

TEST(HttpBodyTest, ChunkedRejectsPayloadThatDoesNotEndInCrLf) {
    Buffer source;
    source.append(std::string_view{"3\r\nabcXX0\r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_MALFORMED_REQUEST);
}

TEST(HttpBodyTest, ChunkedRejectsAChunkAboveTheBodyLimit) {
    Buffer source;
    source.append(std::string_view{"10\r\n0123456789abcdef\r\n0\r\n\r\n"});
    BodyLimits limits;
    limits.max_body_size = 8;
    BodyReader reader{FramingPolicy::CHUNKED, 0, limits};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_BODY_TOO_LARGE);
}

TEST(HttpBodyTest, ChunkedBoundsTheExtensionBudget) {
    BodyLimits limits;
    limits.max_chunk_extension_bytes = 4;
    Buffer source;
    source.append(std::string_view{"1;averylongextension\r\na\r\n0\r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED, 0, limits};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_BODY_TOO_LARGE);

    // A size line longer than the extension budget with no CRLF in sight is accepted as a
    // prefix at first and refused once it clearly cannot be one.
    Buffer runaway;
    runaway.append(std::string_view{"1;"});
    BodyReader bounded{FramingPolicy::CHUNKED, 0, limits};
    const auto waiting = bounded.next(runaway);
    ASSERT_FALSE(waiting.has_value());
    EXPECT_EQ(waiting.error(), ErrorCode::TRUNCATED);
    runaway.append(std::string_view{"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"});
    const auto refused = bounded.next(runaway);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::HTTP_MALFORMED_REQUEST);
}

TEST(HttpBodyTest, ChunkedBoundsTheTrailerBudgetByBytesAndCount) {
    BodyLimits limits;
    limits.max_trailer_bytes = 16;
    Buffer source;
    source.append(std::string_view{"0\r\nA-Long-Trailer-Name: 0123456789\r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED, 0, limits};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_BODY_TOO_LARGE);

    BodyLimits counted;
    counted.max_trailer_count = 1;
    Buffer many;
    many.append(std::string_view{"0\r\nA: 1\r\nB: 2\r\n\r\n"});
    BodyReader crowded{FramingPolicy::CHUNKED, 0, counted};
    const auto refused = crowded.next(many);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::HTTP_TOO_MANY_HEADERS);
}

TEST(HttpBodyTest, ChunkedRejectsATrailerWithoutAColon) {
    Buffer source;
    source.append(std::string_view{"0\r\nNotAField\r\n\r\n"});
    BodyReader reader{FramingPolicy::CHUNKED};
    const auto chunk = reader.next(source);
    ASSERT_FALSE(chunk.has_value());
    EXPECT_EQ(chunk.error(), ErrorCode::HTTP_MALFORMED_REQUEST);
}

// A close-delimited body has no length to wait for, so only the caller's knowledge that the
// peer closed can end it. Until then an empty buffer means "read more", not "done".
TEST(HttpBodyTest, CloseDelimitedEndsOnlyWhenTheCallerSaysSo) {
    Buffer source;
    BodyReader reader{FramingPolicy::CLOSE_DELIMITED};

    const auto waiting = reader.next(source);
    ASSERT_FALSE(waiting.has_value());
    EXPECT_EQ(waiting.error(), ErrorCode::TRUNCATED);

    source.append(std::string_view{"tail"});
    auto chunk = reader.next(source);
    ASSERT_TRUE(chunk.has_value());
    EXPECT_EQ(chunk.value().data, "tail");
    EXPECT_FALSE(chunk.value().end);
    EXPECT_FALSE(reader.ended());

    ASSERT_TRUE(reader.finish().has_value());
    EXPECT_TRUE(reader.ended());
    const auto after = reader.next(source);
    ASSERT_TRUE(after.has_value());
    EXPECT_TRUE(after.value().end);
}

TEST(HttpBodyTest, FinishIsRefusedForAFramingThatEndsItself) {
    Buffer source;
    BodyReader reader{FramingPolicy::CONTENT_LENGTH, 0};
    const auto finished = reader.finish();
    ASSERT_FALSE(finished.has_value());
    EXPECT_EQ(finished.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpBodyTest, WriterPromisesExactlyTheDeclaredLength) {
    BodyWriter writer{FramingPolicy::CONTENT_LENGTH, 5};
    ASSERT_TRUE(writer.write(std::string_view{"hello"}).has_value());
    EXPECT_EQ(writer.pending(), "hello");
    EXPECT_EQ(writer.body_bytes(), 5U);

    ASSERT_TRUE(writer.finish().has_value());
    EXPECT_TRUE(writer.ended());
    EXPECT_EQ(writer.pending(), "hello");
}

TEST(HttpBodyTest, WriterRefusesToOverrunTheDeclaredLength) {
    BodyWriter writer{FramingPolicy::CONTENT_LENGTH, 2};
    const auto written = writer.write(std::string_view{"abc"});
    ASSERT_FALSE(written.has_value());
    EXPECT_EQ(written.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_TRUE(writer.pending().empty());

    BodyWriter short_writer{FramingPolicy::CONTENT_LENGTH, 4};
    ASSERT_TRUE(short_writer.write(std::string_view{"ab"}).has_value());
    const auto finished = short_writer.finish();
    ASSERT_FALSE(finished.has_value());
    EXPECT_EQ(finished.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(HttpBodyTest, WriterFramesChunksWithLowercaseHexAndHonoursTheSliceSize) {
    BodyLimits limits;
    limits.max_chunk_size = 3;
    BodyWriter writer{FramingPolicy::CHUNKED, 0, limits};
    ASSERT_TRUE(writer.write(std::string_view{"abcdefg"}).has_value());
    EXPECT_EQ(writer.pending(), "3\r\nabc\r\n3\r\ndef\r\n1\r\ng\r\n");

    // The connection drains what it could write, then asks for the rest: the two whole
    // chunks are 16 wire bytes, so the partial third chunk is what is left.
    writer.consume(16);
    EXPECT_EQ(writer.pending(), "1\r\ng\r\n");
    writer.consume(writer.pending().size());
    EXPECT_TRUE(writer.pending().empty());

    HttpTrailerList trailers;
    trailers.emplace_back("Checksum", "42");
    ASSERT_TRUE(writer.finish(trailers).has_value());
    EXPECT_EQ(writer.pending(), "0\r\nChecksum: 42\r\n\r\n");
    EXPECT_TRUE(writer.ended());
}

TEST(HttpBodyTest, WriterRefusesTrailersOnAFramingThePeerWouldNotRead) {
    BodyWriter writer{FramingPolicy::CONTENT_LENGTH, 0};
    HttpTrailerList trailers;
    trailers.emplace_back("Checksum", "42");
    const auto finished = writer.finish(trailers);
    ASSERT_FALSE(finished.has_value());
    EXPECT_EQ(finished.error(), ErrorCode::INVALID_ARGUMENT);

    BodyWriter chunked{FramingPolicy::CHUNKED};
    HttpTrailerList invalid;
    invalid.emplace_back("Bad Name", "1");
    const auto refused = chunked.finish(invalid);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);
    // Refused before a byte went out: the peer never sees a half-written last chunk.
    EXPECT_TRUE(chunked.pending().empty());
}

TEST(HttpBodyTest, WriterRefusesABodylessWriteAndAPayloadAboveTheLimit) {
    BodyWriter bodyless{FramingPolicy::BODYLESS};
    const auto refused = bodyless.write(std::string_view{"x"});
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INVALID_ARGUMENT);

    BodyLimits limits;
    limits.max_body_size = 2;
    BodyWriter bounded{FramingPolicy::CHUNKED, 0, limits};
    const auto too_large = bounded.write(std::string_view{"abc"});
    ASSERT_FALSE(too_large.has_value());
    EXPECT_EQ(too_large.error(), ErrorCode::HTTP_BODY_TOO_LARGE);
}

// The two halves have to agree: whatever the writer puts on the wire, the reader must take
// back off it, trailers included. This is the only test that pins both sides at once.
TEST(HttpBodyTest, WriterOutputReadsBackThroughTheReader) {
    BodyLimits limits;
    limits.max_chunk_size = 4;
    BodyWriter writer{FramingPolicy::CHUNKED, 0, limits};
    ASSERT_TRUE(writer.write(std::string_view{"streaming body"}).has_value());
    HttpTrailerList trailers;
    trailers.emplace_back("Digest", "sha-256=abc");
    ASSERT_TRUE(writer.finish(trailers).has_value());

    Buffer source;
    source.append(writer.pending());
    BodyReader reader{FramingPolicy::CHUNKED};
    std::string decoded;
    for (;;) {
        auto chunk = reader.next(source);
        ASSERT_TRUE(chunk.has_value());
        decoded.append(chunk.value().data.data(), chunk.value().data.size());
        if (chunk.value().end) {
            break;
        }
    }
    EXPECT_EQ(decoded, "streaming body");
    ASSERT_EQ(reader.trailers().size(), 1U);
    EXPECT_EQ(reader.trailers()[0].first, "Digest");
    EXPECT_EQ(reader.trailers()[0].second, "sha-256=abc");
    EXPECT_EQ(source.size(), 0U);
}

}  // namespace
