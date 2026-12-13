#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;

std::string as_string(const Buffer& buffer) {
    return buffer.to_string();
}

TEST(BufferTest, AppendsAndViewsBytes) {
    Buffer buffer;
    EXPECT_TRUE(buffer.empty());
    EXPECT_EQ(buffer.size(), 0U);
    EXPECT_EQ(buffer.data(), nullptr);

    buffer.append(std::string_view("abc"));
    buffer.append_byte(static_cast<std::uint8_t>('d'));

    EXPECT_FALSE(buffer.empty());
    EXPECT_EQ(buffer.size(), 4U);
    EXPECT_EQ(as_string(buffer), "abcd");
    EXPECT_EQ(buffer.view().size(), 4U);
}

TEST(BufferTest, ConsumeAdvancesTheReadCursor) {
    Buffer buffer("abcdef");
    buffer.consume(2);

    EXPECT_EQ(buffer.size(), 4U);
    EXPECT_EQ(as_string(buffer), "cdef");
}

TEST(BufferTest, ConsumingEverythingClearsTheBuffer) {
    Buffer buffer("abc");
    buffer.consume(3);

    EXPECT_TRUE(buffer.empty());
    EXPECT_EQ(buffer.size(), 0U);

    buffer.consume(10);
    EXPECT_TRUE(buffer.empty());
}

TEST(BufferTest, AppendAfterPartialConsumeKeepsTheOrder) {
    Buffer buffer("abcdef");
    buffer.consume(3);
    buffer.append(std::string_view("ghi"));

    EXPECT_EQ(as_string(buffer), "defghi");
    EXPECT_EQ(buffer.size(), 6U);
}

TEST(BufferTest, WritableProvidesExactlyTheRequestedSize) {
    Buffer buffer;
    const tinyrpc::MutableBufferView room = buffer.writable(4);
    ASSERT_EQ(room.size(), 4U);
    room[0] = 'a';
    room[1] = 'b';
    room[2] = 'c';
    room[3] = 'd';
    EXPECT_EQ(buffer.size(), 0U) << "writable() must not publish the bytes";

    buffer.commit(4);
    EXPECT_EQ(buffer.size(), 4U);
    EXPECT_EQ(as_string(buffer), "abcd");
}

TEST(BufferTest, WritableGrowsPastDoubleTheCapacityWhenAsked) {
    Buffer buffer;
    // The encoder asks for the whole frame in one go; the request must be
    // honoured even when it is larger than twice the current storage.
    const std::size_t first = buffer.writable(1024).size();
    ASSERT_EQ(first, 1024U);
    buffer.commit(first);

    const std::size_t huge = 3U * 1024U * 1024U;
    const tinyrpc::MutableBufferView room = buffer.writable(huge);
    EXPECT_EQ(room.size(), huge);
    buffer.commit(huge);
    EXPECT_EQ(buffer.size(), first + huge);
}

TEST(BufferTest, WritableChunkGrowsByDoublingUpToTheRequestedAmount) {
    Buffer buffer;
    // A fresh buffer hands out a small chunk first, so an idle peer does not
    // cost the full read size the connection asks for.
    const std::size_t first = buffer.writable_chunk(64U * 1024U).size();
    EXPECT_GE(first, tinyrpc::BUFFER_STREAM_MIN_CHUNK);
    EXPECT_LT(first, 64U * 1024U);

    const std::size_t second = buffer.writable_chunk(64U * 1024U).size();
    EXPECT_GT(second, first) << "asking again must ramp the storage up";

    // Once the storage holds the requested size, the chunk stops growing.
    buffer.reserve(64U * 1024U);
    buffer.clear();
    EXPECT_EQ(buffer.writable_chunk(64U * 1024U).size(), 64U * 1024U);
}

TEST(BufferTest, WritableChunkStillMakesProgressWhenTheBufferIsFull) {
    Buffer buffer;
    // Fill the storage completely, then ask for the same bound again: a frame
    // that spans more than the current capacity must still get room, otherwise
    // a read loop would spin on a zero length recv().
    const tinyrpc::MutableBufferView first = buffer.writable_chunk(64U * 1024U);
    const std::size_t filled = first.size();
    buffer.commit(filled);
    ASSERT_EQ(buffer.size(), filled);
    ASSERT_EQ(buffer.capacity(), filled);

    const tinyrpc::MutableBufferView second = buffer.writable_chunk(64U * 1024U);
    EXPECT_GT(second.size(), 0U);
    buffer.commit(second.size());
    EXPECT_EQ(buffer.size(), filled + second.size());
}

TEST(BufferTest, BufferViewSurvivesConsumeBoundaries) {
    Buffer buffer("abcdefghij");
    buffer.consume(4);
    buffer.append(std::string_view("kl"));
    EXPECT_EQ(as_string(buffer), "efghijkl");
    EXPECT_EQ(buffer.view().as_string_view(), "efghijkl");
    EXPECT_EQ(buffer.view().drop(6).as_string_view(), "kl");
}

TEST(BufferTest, ReclaimsThePrefixWhenTheTailRunsOut) {
    Buffer buffer;
    buffer.reserve(8);
    buffer.append(std::string_view("abcdefgh"));
    const std::size_t capacity = buffer.capacity();
    buffer.consume(4);

    // The consumed prefix is reclaimed instead of growing the storage.
    buffer.append(std::string_view("ijkl"));
    EXPECT_EQ(as_string(buffer), "efghijkl");
    EXPECT_EQ(buffer.capacity(), capacity);
}

TEST(BufferTest, ResizeTruncatesTheTailAndKeepsThePrefix) {
    Buffer buffer("abcdef");
    buffer.resize(3);
    EXPECT_EQ(as_string(buffer), "abc");

    buffer.consume(1);
    buffer.resize(1);
    EXPECT_EQ(as_string(buffer), "b");

    buffer.resize(0);
    EXPECT_TRUE(buffer.empty());
}

TEST(BufferTest, ReserveDoesNotChangeTheContent) {
    Buffer buffer("abc");
    buffer.reserve(4096);

    EXPECT_EQ(buffer.size(), 3U);
    EXPECT_GE(buffer.capacity(), 4096U);
    EXPECT_EQ(as_string(buffer), "abc");
}

TEST(BufferTest, CopyIsIndependent) {
    Buffer source("xyz");
    source.consume(1);
    Buffer copy(source);

    EXPECT_EQ(as_string(copy), "yz");
    source.append(std::string_view("!"));
    EXPECT_EQ(as_string(source), "yz!");
    EXPECT_EQ(as_string(copy), "yz");

    Buffer assigned;
    assigned.append(std::string_view("old"));
    assigned = copy;
    EXPECT_EQ(as_string(assigned), "yz");
}

TEST(BufferTest, MoveTransfersStorageAndEmptiesTheSource) {
    Buffer source("payload");
    Buffer moved(std::move(source));

    EXPECT_EQ(as_string(moved), "payload");
    EXPECT_TRUE(source.empty());  // NOLINT(bugprone-use-after-move)

    Buffer assigned;
    assigned.append(std::string_view("drop"));
    assigned = std::move(moved);
    EXPECT_EQ(as_string(assigned), "payload");
    EXPECT_TRUE(moved.empty());  // NOLINT(bugprone-use-after-move)
}

TEST(BufferTest, InterleavedAppendAndConsumeKeepsTheData) {
    Buffer buffer;
    std::string expected;
    for (int round = 0; round < 500; ++round) {
        const std::string chunk = "frame-" + std::to_string(round) + "|";
        buffer.append(std::string_view(chunk));
        expected += chunk;
        // Keep two bytes behind the cursor so the prefix stays non-empty.
        if (buffer.size() > 2U) {
            const std::size_t drop = buffer.size() - 2U;
            buffer.consume(drop);
            expected.erase(0, drop);
        }
        ASSERT_EQ(as_string(buffer), expected) << "round " << round;
    }
}

// A pin is not a copy: the share reads the same addresses, so a request that a
// worker answers costs no second copy of the payload.
TEST(BufferTest, PinsBytesWithoutCopyingThem) {
    Buffer source;
    source.append(std::string_view("prefix-payload-suffix"));
    const tinyrpc::BufferView payload(source.data() + 7, 7);

    Buffer share = source.pin(payload);

    EXPECT_TRUE(share.shared());
    EXPECT_TRUE(share.pinned());
    EXPECT_EQ(share.data(), payload.data());
    EXPECT_EQ(share.size(), 7U);
    // No room to write: everything from the share's last byte onwards belongs to
    // the lender, so the first write detaches instead of appending in place.
    EXPECT_EQ(share.capacity(),
              share.size() + static_cast<std::size_t>(payload.data() - source.data()));
    EXPECT_EQ(share.to_string(), "payload");
}

// The lender refills while the share is out. Compaction and growth would move the
// bytes the share names, so the lender copies its live region into storage of its
// own first, and the share keeps reading what it was handed.
TEST(BufferTest, AShareKeepsItsBytesWhenTheLenderRefills) {
    Buffer source;
    source.append(std::string_view("firstsecond"));

    const tinyrpc::BufferView first(source.data(), 5);
    Buffer share = source.pin(first);
    source.consume(5);

    // Enough to force a reclaim of a non-empty prefix followed by real growth.
    source.append(std::string(2 * tinyrpc::BUFFER_STREAM_MIN_CHUNK, 'z'));

    EXPECT_EQ(share.to_string(), "first");
    EXPECT_EQ(source.as_string_view().substr(0, 6), "second");
    EXPECT_FALSE(source.shared());
}

// A handler is allowed to mutate the request it was handed. It must not be able
// to write the lender's bytes: the first write detaches the share.
TEST(BufferTest, AWriteThroughAShareDetachesItFromTheLender) {
    Buffer source;
    source.append(std::string_view("abc"));

    Buffer share = source.pin(source.view());
    share.append(std::string_view("def"));

    EXPECT_EQ(source.to_string(), "abc");
    EXPECT_EQ(share.to_string(), "abcdef");
    EXPECT_FALSE(share.pinned());
    EXPECT_FALSE(share.shared());
}

// A copied share is a value, not a second owner: writing the copy cannot reach
// the lender either, and the lender keeps its own bytes.
TEST(BufferTest, ACopyOfAShareOwnsItsBytes) {
    Buffer source;
    source.append(std::string_view("abc"));

    const Buffer share = source.pin(source.view());
    Buffer copy(share);
    copy.append(std::string_view("xyz"));

    EXPECT_EQ(source.to_string(), "abc");
    EXPECT_EQ(share.to_string(), "abc");
    EXPECT_EQ(copy.to_string(), "abcxyz");
}

// Pinning an empty range is not a share: a frame without a payload must not keep
// a whole read buffer alive.
TEST(BufferTest, AnEmptyPinIsNotAShare) {
    Buffer source;
    source.append(std::string_view("abc"));

    Buffer share = source.pin(tinyrpc::BufferView());
    EXPECT_TRUE(share.empty());
    EXPECT_FALSE(share.shared());
    EXPECT_FALSE(share.pinned());
}

// Dropping the live region while a share reads it must not let the next append
// write where the share is looking: the cursor moves past the bytes instead, and
// the first write that needs room detaches.
TEST(BufferTest, ClearingTheLenderDoesNotOverwriteAShare) {
    Buffer source;
    source.append(std::string_view("payload"));

    Buffer share = source.pin(source.view());
    source.clear();
    source.append(std::string_view("next"));

    EXPECT_EQ(share.to_string(), "payload");
    EXPECT_EQ(source.to_string(), "next");
    // No copy was needed: the lender kept sharing the storage and appended past
    // the bytes the share names.
    EXPECT_GE(source.data(), share.data() + share.size());
}

}  // namespace
