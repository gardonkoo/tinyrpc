#include <cstdint>
#include <new>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/detail/no_init_allocator.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::make_error;
using tinyrpc::make_ok;
using ::tinyrpc::util::detail::NoInitAllocator;

TEST(ExpectedEdgeTest, AssignsBetweenStates) {
    Expected<int, ErrorCode> left(1);
    Expected<int, ErrorCode> right(2);
    left = right;
    ASSERT_TRUE(left.has_value());
    EXPECT_EQ(left.value(), 2);

    Expected<int, ErrorCode> failed = make_error<int>(ErrorCode::IO_ERROR);
    failed = make_error<int>(ErrorCode::TRUNCATED);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::TRUNCATED);

    failed = right;
    ASSERT_TRUE(failed.has_value());
    EXPECT_EQ(failed.value(), 2);

    left = make_error<int>(ErrorCode::PARSE_ERROR);
    ASSERT_FALSE(left.has_value());
    EXPECT_EQ(left.error(), ErrorCode::PARSE_ERROR);

    left = std::move(right);
    ASSERT_TRUE(left.has_value());
    EXPECT_EQ(left.value(), 2);

    Expected<int, ErrorCode> moved = std::move(left);
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(moved.value(), 2);
}

TEST(ExpectedEdgeTest, AssignsTheVoidSpecialisation) {
    Expected<void, ErrorCode> ok = make_ok();
    Expected<void, ErrorCode> failed(ErrorCode::SERVICE_NOT_FOUND);
    EXPECT_FALSE(failed.has_value());

    ok = failed;
    EXPECT_FALSE(ok.has_value());
    EXPECT_EQ(ok.error(), ErrorCode::SERVICE_NOT_FOUND);

    failed = make_ok();
    EXPECT_TRUE(failed.has_value());

    Expected<void, ErrorCode> moved = std::move(failed);
    EXPECT_TRUE(moved.has_value());

    Expected<void, ErrorCode> other(ErrorCode::OVERLOADED);
    other = std::move(moved);
    EXPECT_TRUE(other.has_value());
}

TEST(ExpectedEdgeTest, ReadingAValueFromAnErrorAborts) {
    const Expected<int, ErrorCode> failed = make_error<int>(ErrorCode::IO_ERROR);
    EXPECT_DEATH({ (void)failed.value(); }, "");
}

TEST(BufferEdgeTest, GrowsAndCompactsForAChunkedRead) {
    Buffer buffer;
    buffer.append("hello world", 11);
    buffer.consume(8);
    ASSERT_EQ(buffer.size(), 3U);
    EXPECT_EQ(buffer.view().as_string_view(), "rld");

    // The live bytes sit in the middle of the storage, so a large chunk request
    // has to compact before it can hand out room.
    const auto room = buffer.writable_chunk(64U * 1024U);
    EXPECT_GE(room.size(), 4096U);
    EXPECT_EQ(buffer.view().as_string_view(), "rld");

    // A request the doubled capacity would overshoot is trimmed to what the
    // storage can hold after the growth.
    buffer.append(std::string(5000, 'x'));
    EXPECT_EQ(buffer.writable_chunk(5000U).size(), 5000U);

    Buffer resized;
    resized.append("hello world", 11);
    resized.consume(8);
    resized.resize(resized.size() + 4);
    EXPECT_EQ(resized.size(), 7U);
    resized.resize(2);
    EXPECT_EQ(resized.size(), 2U);
    resized.resize(0);
    EXPECT_TRUE(resized.empty());
}

TEST(BufferEdgeTest, KeepsTheTailWhenTheChunkFits) {
    Buffer buffer;
    buffer.append("abc", 3);
    const auto room = buffer.writable_chunk(1);
    ASSERT_FALSE(room.empty());
    EXPECT_EQ(buffer.view().as_string_view(), "abc");
}

TEST(NoInitAllocatorTest, RefusesMoreThanItCanAddress) {
    ::tinyrpc::util::detail::NoInitAllocator<std::uint64_t> allocator;
    EXPECT_THROW((void)allocator.allocate(allocator.max_size() + 1), std::bad_alloc);
}

}  // namespace
