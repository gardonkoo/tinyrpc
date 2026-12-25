#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/log/rotating_file_sink.hpp"

namespace {

using tinyrpc::log::AsyncLogger;
using tinyrpc::log::Level;
using tinyrpc::log::LogFilePolicy;
using tinyrpc::log::RotatingFileSink;
using tinyrpc::util::internal::numbered_path;

std::string temp_path(const char* name) {
    return ::testing::TempDir() + "tinyrpc_log_" + name;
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

std::size_t count_lines(const std::string& text) {
    std::size_t lines = 0;
    for (const char character : text) {
        if (character == '\n') {
            ++lines;
        }
    }
    return lines;
}

// The sink's promise is the log's: a batch lands whole, the history is counted rather than
// discarded, and a write that cannot land is counted rather than retried.
TEST(LogRotatingFileSinkTest, RotatesBeforeTheBatchThatWouldOvershoot) {
    const std::string path = temp_path("boundary.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));

    RotatingFileSink sink(path, LogFilePolicy{8, 3});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("12345"));
    EXPECT_EQ(sink.rotations(), 0U);

    // Five bytes plus four would make nine, so the five move to `.1` first and the batch that
    // caused the rotation is written whole into a fresh file.
    ASSERT_TRUE(sink.write("6789"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(sink.bytes(), 4U);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "12345");
    EXPECT_EQ(read_all(path), "6789");
}

TEST(LogRotatingFileSinkTest, KeepsOnlyTheGenerationsThePolicyNames) {
    const std::string path = temp_path("count.log");
    for (std::uint32_t index = 1; index <= 4; ++index) {
        remove_if_present(numbered_path(path, index));
    }

    // Three files in total: the live one and `.1`..`.2`. The fourth rotation has to drop the
    // oldest generation rather than leave a fourth file behind.
    RotatingFileSink sink(path, LogFilePolicy{4, 3});
    ASSERT_TRUE(sink.open().has_value());
    for (const char* block : {"aaaa", "bbbb", "cccc", "dddd"}) {
        ASSERT_TRUE(sink.write(block));
    }
    EXPECT_EQ(read_all(path), "dddd");
    EXPECT_EQ(read_all(numbered_path(path, 1)), "cccc");
    EXPECT_EQ(read_all(numbered_path(path, 2)), "bbbb");
    EXPECT_EQ(read_all(numbered_path(path, 3)), "");
}

TEST(LogRotatingFileSinkTest, KeepsNoHistoryWhenThePolicyKeepsOneFile) {
    const std::string path = temp_path("single.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));

    RotatingFileSink sink(path, LogFilePolicy{4, 1});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("aaaa"));
    ASSERT_TRUE(sink.write("bbbb"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(read_all(path), "bbbb");
    EXPECT_EQ(read_all(numbered_path(path, 1)), "");
}

TEST(LogRotatingFileSinkTest, WritesABatchLargerThanTheLimitWhole) {
    const std::string path = temp_path("oversized.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));

    RotatingFileSink sink(path, LogFilePolicy{4, 3});
    ASSERT_TRUE(sink.open().has_value());
    // A batch that cannot fit in any file still lands in one piece: rotating an empty file would
    // only produce empty generations and could never make room for it.
    ASSERT_TRUE(sink.write("0123456789"));
    EXPECT_EQ(sink.rotations(), 0U);
    EXPECT_EQ(read_all(path), "0123456789");

    ASSERT_TRUE(sink.write("x"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "0123456789");
    EXPECT_EQ(read_all(path), "x");
}

TEST(LogRotatingFileSinkTest, ContinuesTheSizeOfTheFileItOpened) {
    const std::string path = temp_path("continue.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));
    write_all(path, "header");

    // Six bytes are already there, so a three byte batch is what overshoots an eight byte limit.
    // A sink that started counting from zero would append instead and grow the file past it.
    RotatingFileSink sink(path, LogFilePolicy{8, 3});
    ASSERT_TRUE(sink.open().has_value());
    EXPECT_EQ(sink.bytes(), 6U);
    ASSERT_TRUE(sink.write("abc"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "header");
    EXPECT_EQ(read_all(path), "abc");
}

TEST(LogRotatingFileSinkTest, TrimsAHistoryAnEarlierRunLeftLonger) {
    const std::string path = temp_path("trim.log");
    for (std::uint32_t index = 1; index <= 4; ++index) {
        remove_if_present(numbered_path(path, index));
    }
    remove_if_present(path);
    write_all(numbered_path(path, 1), "one");
    write_all(numbered_path(path, 3), "three");
    write_all(numbered_path(path, 4), "four");

    // Two files of history is what this policy keeps, so everything above `.2` goes when the
    // sink opens -- otherwise those generations would sit there for good, since a rotation only
    // ever looks below `max_files`.
    RotatingFileSink sink(path, LogFilePolicy{1024, 3});
    ASSERT_TRUE(sink.open().has_value());
    EXPECT_EQ(read_all(numbered_path(path, 1)), "one");
    EXPECT_EQ(read_all(numbered_path(path, 3)), "");
    EXPECT_EQ(read_all(numbered_path(path, 4)), "");
}

TEST(LogRotatingFileSinkTest, CountsWhatItCouldNotWrite) {
    RotatingFileSink unopened(temp_path("unopened.log"), LogFilePolicy{1024, 3});
    EXPECT_FALSE(unopened.is_open());
    EXPECT_FALSE(unopened.write("lost"));
    EXPECT_EQ(unopened.dropped(), 1U);

    RotatingFileSink nowhere("/nonexistent-directory/tinyrpc/log.log", LogFilePolicy{1024, 3});
    const auto result = nowhere.open();
    ASSERT_FALSE(result.has_value());
    EXPECT_FALSE(nowhere.is_open());
}

TEST(LogRotatingFileSinkTest, LosesNoLineWhenTheLoggerRotatesThroughIt) {
    const std::string path = temp_path("logger.log");
    remove_if_present(path);
    for (std::uint32_t index = 1; index <= 128; ++index) {
        remove_if_present(numbered_path(path, index));
    }

    // Small files and room for every generation, so the total line count across the live file and
    // its history is what the caller logged: a rotation that lost a generation would show up here
    // as a missing block of records.
    static constexpr int RECORDS = 2000;
    static constexpr std::size_t PAGE = 4096;
    AsyncLogger logger(1024);
    ASSERT_TRUE(logger.set_file(path, LogFilePolicy{PAGE, 128}).has_value());
    ASSERT_TRUE(logger.start().has_value());
    for (int index = 0; index < RECORDS; ++index) {
        logger.log(Level::INFO, __FILE__, __LINE__, "rotating record");
    }
    logger.stop();

    std::size_t lines = count_lines(read_all(path));
    for (std::uint32_t index = 1; index <= 128; ++index) {
        lines += count_lines(read_all(numbered_path(path, index)));
    }
    EXPECT_EQ(lines, static_cast<std::size_t>(RECORDS));
    EXPECT_EQ(logger.dropped_count(), 0U);
    // The page is small enough that 2000 records cannot fit in one, so the history has to exist.
    EXPECT_FALSE(read_all(numbered_path(path, 1)).empty());

    for (std::uint32_t index = 1; index <= 128; ++index) {
        remove_if_present(numbered_path(path, index));
    }
    remove_if_present(path);
}

}  // namespace
