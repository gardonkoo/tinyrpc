#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
// std::size_t is the type this file counts bytes and lines in; <cstdio> happens to declare it too,
// which is what makes the include gate offer to drop this line. It stays: <cstdio> is here for
// remove(), not to lend this file its size type.
#include <cstddef>  // IWYU pragma: keep
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/log/rotating_file_sink.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::log::AsyncLogger;
using tinyrpc::log::Level;
using tinyrpc::log::LogFilePolicy;
using tinyrpc::log::RotatingFileSink;
using tinyrpc::util::internal::numbered_path;

// A codec whose suffix is the assertion: it reverses its input, which is enough for a case to
// tell that the bytes really went through it, and names what it writes ".rev". Choosing a codec
// that is not one of the shipped backends is the point -- a sink that compresses generations has
// no business depending on zlib to prove it.
class ReversingCompressor final : public tinyrpc::codec::Compressor {
public:
    tinyrpc::Expected<void> compress(tinyrpc::BufferView input,
                                     tinyrpc::Buffer& output) const override {
        if (input.empty()) {
            return tinyrpc::ErrorCode::INVALID_ARGUMENT;
        }
        compress_calls_.fetch_add(1, std::memory_order_relaxed);
        std::string reversed(input.as_string_view().rbegin(), input.as_string_view().rend());
        output.clear();
        output.append(tinyrpc::BufferView(std::string_view(reversed)));
        return tinyrpc::make_ok();
    }

    tinyrpc::Expected<void> decompress(tinyrpc::BufferView input, std::size_t bound,
                                       tinyrpc::Buffer& output) const override {
        if (input.size() > bound) {
            return tinyrpc::ErrorCode::LIMIT_EXCEEDED;
        }
        std::string reversed(input.as_string_view().rbegin(), input.as_string_view().rend());
        output.clear();
        output.append(tinyrpc::BufferView(std::string_view(reversed)));
        return tinyrpc::make_ok();
    }

    std::optional<std::size_t> declared_size(tinyrpc::BufferView input) const noexcept override {
        return input.size();
    }

    std::uint32_t feature() const noexcept override { return 0; }

    std::string_view suffix() const noexcept override { return ".rev"; }

    std::size_t compress_calls() const noexcept {
        return compress_calls_.load(std::memory_order_relaxed);
    }

private:
    mutable std::atomic<std::size_t> compress_calls_{0};
};

// A codec that refuses everything, which is what a bad build, a full temp directory or a bug in a
// real backend looks like from the sink's side.
class RefusingCompressor final : public tinyrpc::codec::Compressor {
public:
    tinyrpc::Expected<void> compress(tinyrpc::BufferView, tinyrpc::Buffer&) const override {
        return tinyrpc::ErrorCode::INVALID_ARGUMENT;
    }

    tinyrpc::Expected<void> decompress(tinyrpc::BufferView, std::size_t,
                                       tinyrpc::Buffer&) const override {
        return tinyrpc::ErrorCode::INVALID_ARGUMENT;
    }

    std::optional<std::size_t> declared_size(tinyrpc::BufferView) const noexcept override {
        return std::nullopt;
    }

    std::uint32_t feature() const noexcept override { return 0; }

    std::string_view suffix() const noexcept override { return ".bad"; }
};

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

// A file's own last write is what the age policy reads, so moving that stamp back is how a test
// makes a file old -- no clock seam in the sink, and nothing here waits for real time to pass.
void age_file(const std::string& path, std::chrono::seconds age) {
    std::error_code error;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - age,
                                     error);
    ASSERT_FALSE(error) << path;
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

// A quiet service is the case a size bound cannot serve: nothing is written, so nothing grows,
// and the history would sit where it is until the process ends.
TEST(LogRotatingFileSinkTest, RotatesALiveFileOlderThanThePolicyAllows) {
    const std::string path = temp_path("age_live.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));

    RotatingFileSink sink(path, LogFilePolicy{1U << 20U, 3, std::chrono::seconds{60}});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("quiet"));
    EXPECT_EQ(sink.rotations(), 0U);

    age_file(path, std::chrono::seconds{120});
    sink.maybe_age();
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "quiet");
    EXPECT_EQ(read_all(path), "");
}

TEST(LogRotatingFileSinkTest, DoesNothingWhenNoAgeLimitIsSet) {
    const std::string path = temp_path("age_off.log");
    remove_if_present(path);

    RotatingFileSink sink(path, LogFilePolicy{1U << 20U, 3, std::chrono::seconds{0}});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("kept"));
    age_file(path, std::chrono::seconds{7200});
    sink.maybe_age();
    EXPECT_EQ(sink.rotations(), 0U);
    EXPECT_EQ(read_all(path), "kept");
}

TEST(LogRotatingFileSinkTest, DropsTheGenerationsOlderThanThePolicyAllows) {
    const std::string path = temp_path("age_prune.log");
    for (std::uint32_t index = 1; index <= 3; ++index) {
        remove_if_present(numbered_path(path, index));
    }
    remove_if_present(path);
    write_all(numbered_path(path, 1), "young");
    write_all(numbered_path(path, 2), "old");
    write_all(numbered_path(path, 3), "older");
    age_file(numbered_path(path, 2), std::chrono::seconds{120});
    age_file(numbered_path(path, 3), std::chrono::seconds{240});

    RotatingFileSink sink(path, LogFilePolicy{1U << 20U, 4, std::chrono::seconds{60}});
    ASSERT_TRUE(sink.open().has_value());
    // The count bound keeps all three; only the age of the two oldest is what drops them, and the
    // walk stops at the first generation that is still young.
    sink.maybe_age();
    EXPECT_EQ(read_all(numbered_path(path, 1)), "young");
    EXPECT_EQ(read_all(numbered_path(path, 2)), "");
    EXPECT_EQ(read_all(numbered_path(path, 3)), "");
}

TEST(LogRotatingFileSinkTest, TheLoggerSweepsTheAgeLimitOnRequest) {
    const std::string path = temp_path("age_logger.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));

    AsyncLogger logger(256);
    ASSERT_TRUE(
        logger.set_file(path, LogFilePolicy{1U << 20U, 3, std::chrono::seconds{60}}).has_value());
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::INFO, __FILE__, __LINE__, "swept");
    logger.flush();

    age_file(path, std::chrono::seconds{120});
    logger.maybe_age();
    logger.stop();

    EXPECT_EQ(logger.dropped_count(), 0U);
    EXPECT_NE(read_all(numbered_path(path, 1)).find("swept"), std::string::npos);
    remove_if_present(numbered_path(path, 1));
    remove_if_present(path);
}

// Compression is a property of the generation, not of the writer: the live file stays plain and
// appendable, and a generation is compressed once, after the roll put its bytes on disk.
TEST(LogRotatingFileSinkTest, CompressesAGenerationAsItRotates) {
    const std::string path = temp_path("compressed.log");
    remove_if_present(path);
    for (std::uint32_t index = 1; index <= 3; ++index) {
        remove_if_present(numbered_path(path, index));
        remove_if_present(numbered_path(path, index, ".rev"));
    }

    const auto codec = std::make_shared<ReversingCompressor>();
    RotatingFileSink sink(path, LogFilePolicy{8, 3, std::chrono::seconds{0}, codec});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("12345"));
    ASSERT_TRUE(sink.write("1234"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(sink.compressed(), 1U);
    EXPECT_EQ(sink.compression_failures(), 0U);
    EXPECT_EQ(codec->compress_calls(), 1U);
    // The plain name the roll produced is gone, and the generation says what it is.
    EXPECT_EQ(read_all(numbered_path(path, 1)), "");
    EXPECT_EQ(read_all(numbered_path(path, 1, ".rev")), "54321");

    // The next rotation shifts by the same names, so a second generation lands beside the first.
    ASSERT_TRUE(sink.write("12345678"));
    EXPECT_EQ(sink.rotations(), 2U);
    EXPECT_EQ(read_all(numbered_path(path, 1, ".rev")), "4321");
    EXPECT_EQ(read_all(numbered_path(path, 2, ".rev")), "54321");
}

// A generation that cannot be compressed is still a generation: the plain bytes stay where the
// roll put them and the failure is counted, so a codec's problem never costs a line.
TEST(LogRotatingFileSinkTest, AFailedCompressionKeepsTheGenerationPlain) {
    const std::string path = temp_path("compress_fail.log");
    remove_if_present(path);
    remove_if_present(numbered_path(path, 1));
    remove_if_present(numbered_path(path, 1, ".bad"));

    RotatingFileSink sink(
        path, LogFilePolicy{8, 3, std::chrono::seconds{0}, std::make_shared<RefusingCompressor>()});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("12345"));
    ASSERT_TRUE(sink.write("1234"));
    EXPECT_EQ(sink.rotations(), 1U);
    EXPECT_EQ(sink.compressed(), 0U);
    EXPECT_EQ(sink.compression_failures(), 1U);
    EXPECT_EQ(read_all(numbered_path(path, 1)), "12345");
    EXPECT_EQ(read_all(numbered_path(path, 1, ".bad")), "");
}

// The count bound applies to the compressed names too, which is the pair a rotation has to get
// right: the shift, the roll and the prune all have to agree on the suffix.
TEST(LogRotatingFileSinkTest, CompressedHistoryIsPrunedByCount) {
    const std::string path = temp_path("compress_trim.log");
    remove_if_present(path);
    for (std::uint32_t index = 1; index <= 3; ++index) {
        remove_if_present(numbered_path(path, index));
        remove_if_present(numbered_path(path, index, ".rev"));
    }

    RotatingFileSink sink(path, LogFilePolicy{8, 2, std::chrono::seconds{0},
                                              std::make_shared<ReversingCompressor>()});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("12345"));
    for (int round = 0; round < 6; ++round) {
        ASSERT_TRUE(sink.write("1234"));
    }
    EXPECT_EQ(sink.rotations(), 3U);
    EXPECT_EQ(sink.compressed(), 3U);
    EXPECT_FALSE(read_all(numbered_path(path, 1, ".rev")).empty());
    EXPECT_EQ(read_all(numbered_path(path, 2, ".rev")), "");
    EXPECT_EQ(read_all(numbered_path(path, 2)), "");
}

// A history that switches to compression probes the plain names once per rotation and expects to
// find none. That probe must not read as a failure: a counter moving on every healthy rotation
// would make the line the logger writes about it worthless.
TEST(LogRotatingFileSinkTest, DoesNotCountAPlainTailTheHistoryNeverHad) {
    const std::string path = temp_path("no_plain_tail.log");
    remove_if_present(path);
    for (std::uint32_t index = 1; index <= 3; ++index) {
        remove_if_present(numbered_path(path, index));
        remove_if_present(numbered_path(path, index, ".rev"));
    }

    RotatingFileSink sink(path, LogFilePolicy{8, 2, std::chrono::seconds{0},
                                              std::make_shared<ReversingCompressor>()});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("12345"));
    for (int round = 0; round < 6; ++round) {
        ASSERT_TRUE(sink.write("1234"));
    }
    EXPECT_EQ(sink.rotations(), 3U);
    EXPECT_EQ(sink.history_failures(), 0U);
}

#if !defined(_WIN32)
// A directory of its own with nothing left in it: a case that leaves the mode read-only must not
// make the next run unable to build its fixture, and every answer about it is asked with an
// error_code, because a directory without the search bit fails a plain stat instead of saying no.
void prepare_directory(const std::string& directory) {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
    if (std::filesystem::exists(directory, error)) {
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::replace, error);
        std::filesystem::remove_all(directory, error);
    }
}

// A volume that refuses the move is the case the sink has to survive: the line still lands, the
// steps of the history that did not happen are counted, and the next batch does not pay the whole
// failed shift again. Cygwin reports POSIX permissions, so it takes this path too.
TEST(LogRotatingFileSinkTest, KeepsWritingWhenTheHistoryCannotBeMoved) {
    const std::string directory = temp_path("readonly_dir");
    prepare_directory(directory);
    ASSERT_TRUE(std::filesystem::create_directories(directory));
    std::error_code error;
    const std::string path = directory + "/app.log";

    RotatingFileSink sink(path, LogFilePolicy{16, 3});
    ASSERT_TRUE(sink.open().has_value());
    ASSERT_TRUE(sink.write("first batch\n"));

    // Read and search, no write: the classic read-only directory -- files inside stay readable
    // and appendable, nothing new can be created, renamed or removed.
    std::filesystem::permissions(
        directory, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, error);
    ASSERT_FALSE(error);
    {
        // Root ignores the mode, and a case that cannot make the move fail proves nothing.
        std::ofstream probe(directory + "/probe");
        probe << "x";
        probe.close();
        if (!probe.fail()) {
            std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, error);
            std::filesystem::remove(directory + "/probe", error);
            GTEST_SKIP() << "the directory is still writable, so nothing can refuse the move";
        }
    }

    // This batch wants a rotation the directory will not give it, and still lands.
    EXPECT_TRUE(sink.write("second batch\n"));
    EXPECT_GT(sink.history_failures(), 0U);
    EXPECT_EQ(sink.rotations(), 0U);
    EXPECT_FALSE(std::filesystem::exists(numbered_path(path, 1), error));

    // And the next batches do not retry it: ten more lines cost no further failed shift.
    const std::uint64_t stuck_at = sink.history_failures();
    for (int round = 0; round < 10; ++round) {
        ASSERT_TRUE(sink.write("more\n"));
    }
    EXPECT_EQ(sink.history_failures(), stuck_at);

    // Given the directory back, the rotation lands where the sweep asked for it.
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    ASSERT_FALSE(error);
    sink.maybe_age();
    EXPECT_EQ(sink.rotations(), 1U);
    ASSERT_TRUE(std::filesystem::exists(numbered_path(path, 1)));
    EXPECT_EQ(read_all(numbered_path(path, 1)).find("first batch"), std::size_t{0});
}

// What the counter is for: a running logger turns a move in it into one line where the reader of
// the log will see it -- written straight to the sink, not pushed through the queue its own writer
// thread would then be waiting on.
TEST(LogRotatingFileSinkTest, TheLoggerSaysSoWhenTheHistoryCouldNotBeKept) {
    const std::string directory = temp_path("report_dir");
    prepare_directory(directory);
    ASSERT_TRUE(std::filesystem::create_directories(directory));
    std::error_code error;
    const std::string path = directory + "/app.log";

    AsyncLogger log;
    ASSERT_TRUE(log.set_file(path, LogFilePolicy{16, 2}).has_value());
    ASSERT_TRUE(log.start());
    log.logf(Level::WARN, __FILE__, __LINE__, "the line that fills the file");
    log.flush();

    // Read and search, no write: the classic read-only directory -- files inside stay readable
    // and appendable, nothing new can be created, renamed or removed.
    std::filesystem::permissions(
        directory, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec,
        std::filesystem::perm_options::replace, error);
    ASSERT_FALSE(error);
    {
        // Root ignores the mode, and a case that cannot make the move fail proves nothing.
        std::ofstream probe(directory + "/probe");
        probe << "x";
        probe.close();
        if (!probe.fail()) {
            std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                         std::filesystem::perm_options::replace, error);
            std::filesystem::remove(directory + "/probe", error);
            log.stop();
            GTEST_SKIP() << "the directory is still writable, so nothing can refuse the move";
        }
    }

    for (int round = 0; round < 3; ++round) {
        log.logf(Level::WARN, __FILE__, __LINE__, "a line that wants a rotation it cannot have");
    }
    log.flush();
    log.maybe_age();
    log.stop();
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, error);
    ASSERT_FALSE(error);

    const std::string text = read_all(path);
    EXPECT_NE(text.find("history step(s) could not be done"), std::string::npos) << text;
}
#endif

}  // namespace
