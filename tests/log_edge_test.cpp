#include "tinyrpc/log/logger.hpp"

#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

namespace fs = std::filesystem;
using tinyrpc::ErrorCode;
using tinyrpc::log::AsyncLogger;
using tinyrpc::log::Level;

class LoggerEdgeTest : public ::testing::Test {
protected:
    void SetUp() override {
        static const std::string token = [] {
            std::random_device device;
            return std::to_string(device());
        }();
        directory_ =
            fs::temp_directory_path() / ("tinyrpc-log-" + token + "-" + std::to_string(counter_++));
        std::error_code ignored;
        fs::remove_all(directory_, ignored);
        fs::create_directories(directory_);
    }

    void TearDown() override {
        std::error_code ignored;
        fs::permissions(directory_, fs::perms::owner_all, fs::perm_options::replace, ignored);
        fs::remove_all(directory_, ignored);
    }

    int counter_ = 0;

    static std::string read_all(const fs::path& path) {
        std::ifstream input(path, std::ios::binary);
        std::ostringstream buffer;
        buffer << input.rdbuf();
        return buffer.str();
    }

    fs::path directory_;
};

TEST_F(LoggerEdgeTest, NamesEveryLevel) {
    EXPECT_STREQ(tinyrpc::log::level_name(Level::TRACE), "TRACE");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::DEBUG), "DEBUG");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::INFO), "INFO");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::WARN), "WARN");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::ERROR), "ERROR");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::FATAL), "FATAL");
    EXPECT_STREQ(tinyrpc::log::level_name(Level::OFF), "OFF");
}

TEST_F(LoggerEdgeTest, ReportsASinkItCannotOpen) {
    AsyncLogger logger(64);
    EXPECT_EQ(logger.set_file((directory_ / "missing" / "app.log").string()).error(),
              ErrorCode::LOG_SINK_OPEN_FAILED);
}

TEST_F(LoggerEdgeTest, WritesSynchronouslyBeforeStart) {
    const fs::path path = directory_ / "sync.log";
    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path.string()).has_value());
    logger.set_level(Level::TRACE);

    logger.log(Level::WARN, "file.cpp", 7, "before start");
    logger.logf(Level::INFO, "file.cpp", 8, "value %d", 42);
    logger.logf(Level::INFO, "file.cpp", 9, nullptr);
    logger.log(Level::OFF, "file.cpp", 10, "filtered out");
    logger.flush();

    const std::string text = read_all(path);
    EXPECT_NE(text.find("before start"), std::string::npos);
    EXPECT_NE(text.find("value 42"), std::string::npos);
    EXPECT_EQ(text.find("filtered out"), std::string::npos);

    logger.set_console();
    EXPECT_FALSE(logger.running());
}

TEST_F(LoggerEdgeTest, DrainsTheQueueWhileRunning) {
    const fs::path path = directory_ / "async.log";
    AsyncLogger logger(1024);
    ASSERT_TRUE(logger.set_file(path.string()).has_value());
    ASSERT_TRUE(logger.start().has_value());
    ASSERT_TRUE(logger.start().has_value());
    for (int index = 0; index < 40; ++index) {
        logger.log(Level::INFO, "file.cpp", index, "async line");
    }
    logger.flush();
    logger.stop();
    logger.stop();

    EXPECT_EQ(logger.written_count(), 40U);
    const std::string text = read_all(path);
    EXPECT_NE(text.find("async line"), std::string::npos);
}

TEST_F(LoggerEdgeTest, RotatesTheFileWhenItGrows) {
    const fs::path path = directory_ / "rotate.log";
    {
        std::ofstream seed(path, std::ios::binary);
        seed << "seed";
    }
    fs::resize_file(path, tinyrpc::LOG_MAX_FILE_SIZE);
    ASSERT_EQ(fs::file_size(path), tinyrpc::LOG_MAX_FILE_SIZE);

    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path.string()).has_value());
    logger.log(Level::INFO, "file.cpp", 1, "after rotation");
    logger.set_console();

    EXPECT_TRUE(fs::exists(path.string() + ".1"));
    const std::string text = read_all(path);
    EXPECT_NE(text.find("after rotation"), std::string::npos);
}

TEST_F(LoggerEdgeTest, FallsBackToTheConsoleWhenRotationCannotReopen) {
    const fs::path path = directory_ / "locked.log";
    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path.string()).has_value());
    fs::resize_file(path, tinyrpc::LOG_MAX_FILE_SIZE);
    ASSERT_TRUE(logger.set_file(path.string()).has_value());

    std::error_code ignored;
    fs::permissions(directory_, fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace, ignored);
    logger.log(Level::INFO, "file.cpp", 1, "rotation fails");

    fs::permissions(directory_, fs::perms::owner_all, fs::perm_options::replace, ignored);
    logger.set_console();
}

}  // namespace
