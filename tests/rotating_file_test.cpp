#include <gtest/gtest.h>

#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "tinyrpc/util/internal/rotating_file.hpp"

namespace {

using tinyrpc::util::internal::LiveFile;
using tinyrpc::util::internal::numbered_path;
using tinyrpc::util::internal::shift_numbered_history;

std::string temp_path(const char* name) {
    return ::testing::TempDir() + "tinyrpc_rotation_" + name;
}

void remove_if_present(const std::string& path) {
    std::remove(path.c_str());
}

std::string read_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_all(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

// The primitive holds no promise, so these cases pin mechanics: what is written, what the size
// says, where a roll puts the bytes, and what survives a roll that cannot complete.
TEST(LiveFileTest, AppendsAndCountsWhatItHasWritten) {
    const std::string path = temp_path("append.log");
    remove_if_present(path);
    LiveFile file(path);
    ASSERT_TRUE(file.open());
    EXPECT_EQ(file.bytes(), 0U);
    EXPECT_TRUE(file.append("abc"));
    EXPECT_EQ(file.bytes(), 3U);
    EXPECT_TRUE(file.append("de"));
    EXPECT_EQ(file.bytes(), 5U);
    file.close();
    EXPECT_EQ(read_all(path), "abcde");

    // A second handle on the same path continues the count instead of starting from zero, which
    // is what keeps a restart from rotating a file that is already most of the way to its limit.
    LiveFile again(path);
    ASSERT_TRUE(again.open());
    EXPECT_EQ(again.bytes(), 5U);
}

TEST(LiveFileTest, RollsTheLiveFileToTheGenerationItIsGiven) {
    const std::string path = temp_path("roll.log");
    const std::string generation = numbered_path(path, 1);
    remove_if_present(path);
    remove_if_present(generation);
    LiveFile file(path);
    ASSERT_TRUE(file.open());
    ASSERT_TRUE(file.append("first"));
    EXPECT_TRUE(file.roll_to(generation));
    EXPECT_EQ(file.bytes(), 0U);
    EXPECT_EQ(read_all(generation), "first");
    EXPECT_EQ(read_all(path), "");
    ASSERT_TRUE(file.append("second"));
    ASSERT_TRUE(file.flush());
    EXPECT_EQ(read_all(path), "second");
    EXPECT_EQ(read_all(generation), "first");
}

TEST(LiveFileTest, RollsAwayWhenNoGenerationIsNamed) {
    const std::string path = temp_path("discard.log");
    remove_if_present(path);
    LiveFile file(path);
    ASSERT_TRUE(file.open());
    ASSERT_TRUE(file.append("gone"));
    EXPECT_TRUE(file.roll_to(std::string_view{}));
    EXPECT_EQ(read_all(path), "");
    EXPECT_EQ(file.bytes(), 0U);
}

TEST(LiveFileTest, ReportsARollItCouldNotCompleteAndStaysUsable) {
    const std::string path = temp_path("failed_roll.log");
    remove_if_present(path);
    LiveFile file(path);
    ASSERT_TRUE(file.open());
    ASSERT_TRUE(file.append("orphan"));
    // The destination cannot be created, so the move fails. The live file is still the one the
    // bytes went to -- nothing is lost -- and the answer is the only report that the generation
    // did not land, which is what a caller whose promise covers it has to notice.
    EXPECT_FALSE(file.roll_to(std::string_view("/nonexistent-directory/tinyrpc/rotating.log.1")));
    EXPECT_TRUE(file.is_open());
    EXPECT_EQ(file.bytes(), 6U);
    EXPECT_TRUE(file.append("next"));
    EXPECT_TRUE(file.flush());
    EXPECT_EQ(read_all(path), "orphannext");
}

TEST(LiveFileTest, AFileItCannotOpenWritesNothing) {
    LiveFile file("/nonexistent-directory/tinyrpc/live.log");
    EXPECT_FALSE(file.open());
    EXPECT_FALSE(file.is_open());
    EXPECT_FALSE(file.append("anything"));
    EXPECT_FALSE(file.flush());
    EXPECT_FALSE(file.sync());
}

TEST(LiveFileTest, ShiftsTheHistoryAndDropsTheOldest) {
    const std::string path = temp_path("shift.log");
    for (std::uint32_t index = 1; index <= 3; ++index) {
        remove_if_present(numbered_path(path, index));
    }
    write_all(numbered_path(path, 1), "one");
    write_all(numbered_path(path, 2), "two");
    write_all(numbered_path(path, 3), "three");

    // Four files in total: the live one plus `.1`..`.3`, so `.3` is the oldest and is what has
    // to go, and every remaining generation moves up by one.
    shift_numbered_history(path, 4);
    EXPECT_EQ(read_all(numbered_path(path, 2)), "one");
    EXPECT_EQ(read_all(numbered_path(path, 3)), "two");
    remove_if_present(numbered_path(path, 1));
    EXPECT_EQ(read_all(numbered_path(path, 1)), "");

    // A history of one file has nothing to shift, and asking for it must not remove anything.
    write_all(numbered_path(path, 1), "kept");
    shift_numbered_history(path, 1);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "kept");
}

}  // namespace
