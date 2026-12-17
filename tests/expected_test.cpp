#include "tinyrpc/expected.hpp"
#include "tinyrpc/error_code.hpp"

#include <gtest/gtest.h>
#include <string>
#include <utility>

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

    const Expected<void>& copy = failure;
    EXPECT_EQ(copy.error(), ErrorCode::IO_ERROR);
}

TEST(ExpectedTest, MakeErrorBuildsFailure) {
    const Expected<std::string> failure =
        tinyrpc::make_error<std::string>(ErrorCode::CONNECTION_TIMEOUT);
    ASSERT_FALSE(failure.has_value());
    EXPECT_EQ(failure.error(), ErrorCode::CONNECTION_TIMEOUT);
}

}  // namespace

// ---- merged from tests/expected_assign_test.cpp ----
// Copy and move assignment across the four state transitions of Expected: the
// same-state paths assign in place, the cross-state paths destroy and rebuild.

namespace expected_assign_test {

using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::make_ok;

TEST(ExpectedAssignTest, CopiesBetweenEveryStatePair) {
    Expected<std::string, ErrorCode> value{"one"};
    Expected<std::string, ErrorCode> error = ErrorCode::IO_ERROR;

    // value = value: same state, in place.
    Expected<std::string, ErrorCode> other{"two"};
    other = value;
    EXPECT_EQ(other.value(), "one");

    // value = error: destroy the value, build the error.
    error = other;
    error = Expected<std::string, ErrorCode>(ErrorCode::CONNECTION_CLOSED);
    ASSERT_FALSE(error.has_value());
    EXPECT_EQ(error.error(), ErrorCode::CONNECTION_CLOSED);

    // error = error: same state, in place.
    Expected<std::string, ErrorCode> second_error = ErrorCode::IO_ERROR;
    second_error = error;
    ASSERT_FALSE(second_error.has_value());
    EXPECT_EQ(second_error.error(), ErrorCode::CONNECTION_CLOSED);

    // error = value: destroy the error, build the value.
    second_error = value;
    ASSERT_TRUE(second_error.has_value());
    EXPECT_EQ(second_error.value(), "one");

    // Self assignment of both states must be a no-op.
    auto& self_value = second_error;
    second_error = self_value;
    EXPECT_EQ(second_error.value(), "one");
    auto& self_error = error;
    error = self_error;
    EXPECT_EQ(error.error(), ErrorCode::CONNECTION_CLOSED);
}

TEST(ExpectedAssignTest, MovesBetweenEveryStatePair) {
    Expected<std::string, ErrorCode> source{"payload"};
    Expected<std::string, ErrorCode> target{"old"};

    // value <- value.
    target = std::move(source);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(target.value(), "payload");

    // value <- error.
    Expected<std::string, ErrorCode> failure = ErrorCode::DEADLINE_EXCEEDED;
    target = std::move(failure);
    ASSERT_FALSE(target.has_value());
    EXPECT_EQ(target.error(), ErrorCode::DEADLINE_EXCEEDED);

    // error <- error.
    Expected<std::string, ErrorCode> next_failure = ErrorCode::OVERLOADED;
    target = std::move(next_failure);
    ASSERT_FALSE(target.has_value());
    EXPECT_EQ(target.error(), ErrorCode::OVERLOADED);

    // error <- value.
    Expected<std::string, ErrorCode> recovered{"recovered"};
    target = std::move(recovered);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(target.value(), "recovered");
}

TEST(ExpectedVoidAssignTest, CopiesAndMovesTheStatusOnlySpecialisation) {
    Expected<void, ErrorCode> ok = make_ok();
    Expected<void, ErrorCode> failed = ErrorCode::IO_ERROR;

    EXPECT_TRUE(ok.has_value());
    EXPECT_FALSE(failed.has_value());

    // copy: error -> value, value -> error, then same-state both ways.
    Expected<void, ErrorCode> copy = failed;
    EXPECT_FALSE(copy.has_value());
    copy = ok;
    EXPECT_TRUE(copy.has_value());
    copy = failed;
    EXPECT_FALSE(copy.has_value());
    const Expected<void, ErrorCode> second = failed;
    copy = second;
    EXPECT_FALSE(copy.has_value());

    // move: the same four transitions.
    Expected<void, ErrorCode> moved = ErrorCode::CONNECTION_TIMEOUT;
    moved = std::move(ok);
    EXPECT_TRUE(moved.has_value());
    Expected<void, ErrorCode> late = ErrorCode::SOCKET_IO_ERROR;
    moved = std::move(late);
    EXPECT_FALSE(moved.has_value());
    moved = std::move(failed);
    EXPECT_FALSE(moved.has_value());
    moved = make_ok();
    EXPECT_TRUE(moved.has_value());
}

}  // namespace expected_assign_test
