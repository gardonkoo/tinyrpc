// The response reader on its own: one state machine, fed the same bytes in different slices.
//
// These cases exist because the reader used to be three `for(;;)` loops around a socket, and a
// loop cannot be sliced. What is pinned here is that the state machine answers the same thing
// for every slicing of the same wire bytes -- one byte at a time, in fragments that split a
// CRLF, all at once -- because that is the only way a caller of `advance()` can be sure the
// bytes it appended landed where they belong.
#include "tinyrpc/http/internal/response_reader.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::http::HttpLimits;
using tinyrpc::http::HttpMethod;
using tinyrpc::http::internal::ResponseReader;
using Step = ResponseReader::Step;

// What one slicing of a wire produced: the step that ended it, and how many bytes were never
// consumed (a reused socket has to have none).
struct Feeding {
    Expected<Step> step = Step::NeedBytes;
    std::size_t leftover = 0;
};

// Feeds `wire` to `reader` in slices of `slice` bytes (0 means one slice). When `close_after`
// is set, the peer's end is reported once the bytes run out, which is how a body framed by the
// close is supposed to arrive.
Feeding drive(ResponseReader& reader, std::string_view wire, std::size_t slice,
              bool close_after = false) {
    Feeding result;
    result.step = Step::NeedBytes;
    std::size_t offset = 0;
    while (offset < wire.size()) {
        const std::size_t take = slice == 0 ? wire.size() : std::min(slice, wire.size() - offset);
        // Appended before the step, exactly as a readable callback does with the bytes the
        // socket just handed it.
        reader.incoming().append(wire.substr(offset, take));
        offset += take;
        result.step = reader.advance();
        if (!result.step.has_value() || result.step.value() == Step::Done) {
            result.leftover = reader.incoming().size();
            return result;
        }
    }
    if (close_after) {
        reader.note_peer_closed();
        result.step = reader.advance();
    }
    result.leftover = reader.incoming().size();
    return result;
}

// The slicings every case checks: the extremes and a few awkward sizes in between.
const std::vector<std::size_t> SLICINGS{1, 2, 3, 7, 0};

TEST(HttpResponseReaderTest, ReadsAContentLengthResponseWhateverTheSlicing) {
    const std::string wire =
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice);
        ASSERT_TRUE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.value(), Step::Done) << slice;
        EXPECT_EQ(reader.response().status, 200) << slice;
        EXPECT_EQ(reader.response().reason_phrase, "OK") << slice;
        EXPECT_EQ(reader.response().body, "hello") << slice;
        EXPECT_EQ(outcome.leftover, 0u) << slice;
        EXPECT_TRUE(reader.allows_reuse(true)) << slice;
    }
}

TEST(HttpResponseReaderTest, ReadsAChunkedBodyAndItsTrailersWhateverTheSlicing) {
    const std::string wire =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5\r\nhello\r\n"
        "6;note=1\r\n world\r\n"
        "0\r\nX-Checksum: 42\r\n\r\n";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice);
        ASSERT_TRUE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.value(), Step::Done) << slice;
        EXPECT_EQ(reader.response().body, "hello world") << slice;
        ASSERT_EQ(reader.response().trailers.size(), 1u) << slice;
        EXPECT_EQ(reader.response().trailers.front().first, "X-Checksum") << slice;
        EXPECT_EQ(reader.response().trailers.front().second, "42") << slice;
        EXPECT_EQ(outcome.leftover, 0u) << slice;
        EXPECT_TRUE(reader.allows_reuse(true)) << slice;
    }
}

// No length, no chunking: RFC 9112 reads such a body until the peer closes, so the close is the
// terminator and not an error -- and the socket it closed cannot serve another request.
TEST(HttpResponseReaderTest, TreatsTheCloseAsTheEndOfAnUnframedBody) {
    const std::string wire = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\nbody until close";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice, /*close_after=*/true);
        ASSERT_TRUE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.value(), Step::Done) << slice;
        EXPECT_EQ(reader.response().body, "body until close") << slice;
        EXPECT_FALSE(reader.allows_reuse(true)) << slice;
    }
}

TEST(HttpResponseReaderTest, RefusesAShortBodyWhenThePeerClosesFirst) {
    const std::string wire = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice, /*close_after=*/true);
        ASSERT_FALSE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.error(), ErrorCode::HTTP_PARTIAL_RESPONSE) << slice;
    }
}

// An interim answer is a header block with no body. Handing it back as the answer would describe
// a document the peer never sent as its last, so it is read past instead.
TEST(HttpResponseReaderTest, SkipsInterimAnswersAndReadsTheFinalOne) {
    const std::string wire =
        "HTTP/1.1 103 Early Hints\r\nLink: </style.css>; rel=preload\r\n\r\n"
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice);
        ASSERT_TRUE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.value(), Step::Done) << slice;
        EXPECT_EQ(reader.response().status, 200) << slice;
        EXPECT_EQ(reader.response().body, "ok") << slice;
        EXPECT_EQ(reader.response().header("link"), nullptr) << slice;
    }
}

// A `101` hands the connection to another protocol. This reader has no handshake to continue
// with, so it says so instead of returning a document that is really a protocol switch.
TEST(HttpResponseReaderTest, RefusesAnUpgradeRatherThanTruncatingIt) {
    const std::string wire = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n";
    ResponseReader reader{HttpLimits{}, HttpMethod::GET};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_FALSE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.error(), ErrorCode::HTTP_PROTOCOL_UNSUPPORTED);
}

// 204, 205 and 304 carry no body whatever their headers say; waiting for one would wait for
// bytes that are never coming.
TEST(HttpResponseReaderTest, ReadsABodylessStatusWithoutWaitingForBytes) {
    const std::string wire = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n";
    for (const std::size_t slice : SLICINGS) {
        ResponseReader reader{HttpLimits{}, HttpMethod::GET};
        const Feeding outcome = drive(reader, wire, slice);
        ASSERT_TRUE(outcome.step.has_value()) << slice;
        EXPECT_EQ(outcome.step.value(), Step::Done) << slice;
        EXPECT_EQ(reader.response().status, 204) << slice;
        EXPECT_TRUE(reader.response().body.empty()) << slice;
        EXPECT_TRUE(reader.allows_reuse(true)) << slice;
    }
}

// A HEAD response advertises the length of the body it did not send, and reading that many bytes
// would wait for them forever.
TEST(HttpResponseReaderTest, ReadsAHeadResponseAsBodyless) {
    const std::string wire =
        "HTTP/1.1 200 OK\r\nContent-Length: 512\r\nContent-Type: text/plain\r\n\r\n";
    ResponseReader reader{HttpLimits{}, HttpMethod::HEAD};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_TRUE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.value(), Step::Done);
    EXPECT_TRUE(reader.response().body.empty());
    EXPECT_TRUE(reader.allows_reuse(true));
}

TEST(HttpResponseReaderTest, RefusesAChunkWithoutItsCrlf) {
    const std::string wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhelloXX";
    ResponseReader reader{HttpLimits{}, HttpMethod::GET};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_FALSE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.error(), ErrorCode::HTTP_MALFORMED_RESPONSE);
}

// Bytes past the body belong to a response this reader never asked for. Framing the next request
// past them is not something a caller signed up for, so the socket is not offered for reuse.
TEST(HttpResponseReaderTest, DoesNotOfferReuseWhenBytesRemainPastTheBody) {
    const std::string wire =
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nokHTTP/1.1 200 OK\r\nContent-Length: "
        "2\r\n\r\nok";
    ResponseReader reader{HttpLimits{}, HttpMethod::GET};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_TRUE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.value(), Step::Done);
    EXPECT_EQ(reader.response().body, "ok");
    EXPECT_GT(outcome.leftover, 0u);
    EXPECT_FALSE(reader.allows_reuse(true));
}

// The codings are handed back to the caller that owns the decoders, in the order the peer applied
// them, rather than decoded here where there is nothing to decode with.
TEST(HttpResponseReaderTest, ReportsTheCodingsInTheOrderThePeerAppliedThem) {
    const std::string wire =
        "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Encoding: br\r\n"
        "Content-Length: 0\r\n\r\n";
    ResponseReader reader{HttpLimits{}, HttpMethod::GET};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_TRUE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.value(), Step::Done);
    EXPECT_EQ(reader.content_encoding(), "gzip, br");
}

// A head that never ends is refused by the limit, not waited on until the read deadline.
TEST(HttpResponseReaderTest, RefusesAHeadThatOutgrowsItsLimit) {
    HttpLimits limits;
    limits.max_header_size = 64;
    std::string wire = "HTTP/1.1 200 OK\r\n";
    while (wire.size() < 200) {
        wire += "X-Filler: filler\r\n";
    }
    ResponseReader reader{limits, HttpMethod::GET};
    const Feeding outcome = drive(reader, wire, 0);
    ASSERT_FALSE(outcome.step.has_value());
    EXPECT_EQ(outcome.step.error(), ErrorCode::HTTP_HEADER_TOO_LARGE);
}

}  // namespace
