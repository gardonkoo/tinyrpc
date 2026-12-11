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

}  // namespace
