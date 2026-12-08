#include "tinyrpc/expected.hpp"

#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;

struct MoveOnly {
    explicit MoveOnly(int input) : value(input) {}
    MoveOnly(const MoveOnly&) = delete;
    MoveOnly& operator=(const MoveOnly&) = delete;
    MoveOnly(MoveOnly&&) = default;
    MoveOnly& operator=(MoveOnly&&) = default;

    int value;
};

Expected<MoveOnly> make_move_only(int value) {
    return Expected<MoveOnly>(MoveOnly(value));
}

TEST(ExpectedTest, HoldsValueOrError) {
    Expected<int> value(42);
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(value.value(), 42);
    EXPECT_EQ(*value, 42);
    EXPECT_EQ(value.value_or(7), 42);

    Expected<int> failure(ErrorCode::INVALID_ARGUMENT);
    ASSERT_FALSE(failure.has_value());
    EXPECT_EQ(failure.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::to_string(failure.error()), "INVALID_ARGUMENT");
    EXPECT_EQ(failure.value_or(7), 7);
}

TEST(ExpectedTest, CopiesAndAssignsAcrossStates) {
    Expected<int> value(1);
    Expected<int> copied(value);
    ASSERT_TRUE(copied.has_value());
    EXPECT_EQ(copied.value(), 1);

    Expected<int> failure(ErrorCode::NOT_FOUND);
    Expected<int> copied_failure(failure);
    ASSERT_FALSE(copied_failure.has_value());
    EXPECT_EQ(copied_failure.error(), ErrorCode::NOT_FOUND);

    copied_failure = value;
    ASSERT_TRUE(copied_failure.has_value());
    EXPECT_EQ(copied_failure.value(), 1);

    copied = failure;
    ASSERT_FALSE(copied.has_value());
    EXPECT_EQ(copied.error(), ErrorCode::NOT_FOUND);
}

TEST(ExpectedTest, MovesMoveOnlyValues) {
    Expected<MoveOnly> result = make_move_only(5);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->value, 5);
    EXPECT_EQ((*result).value, 5);

    Expected<MoveOnly> moved(std::move(result));
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(moved->value, 5);
}

TEST(ExpectedVoidTest, CarriesOnlyStatus) {
    const Expected<void> ok = tinyrpc::make_ok();
    EXPECT_TRUE(ok.has_value());

    const Expected<void> failure(ErrorCode::IO_ERROR);
    ASSERT_FALSE(failure.has_value());
    EXPECT_EQ(failure.error(), ErrorCode::IO_ERROR);

    const Expected<void> copy(failure);
    EXPECT_EQ(copy.error(), ErrorCode::IO_ERROR);
}

TEST(ExpectedTest, MakeErrorBuildsFailure) {
    const Expected<std::string> failure =
        tinyrpc::make_error<std::string>(ErrorCode::CONNECTION_TIMEOUT);
    ASSERT_FALSE(failure.has_value());
    EXPECT_EQ(failure.error(), ErrorCode::CONNECTION_TIMEOUT);
}

}  // namespace
