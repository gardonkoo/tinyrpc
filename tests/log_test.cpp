#include "test_socket_compat.hpp"
#include "tinyrpc/log/logger.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::log::AsyncLogger;
using tinyrpc::log::Level;
using tinyrpc::log::LogQueue;

std::string next_path() {
    static std::atomic<int> counter{0};
    // ctest runs one process per case, all of them in this directory, so the
    // counter on its own names the same file in two cases that run at once and
    // they overwrite each other's log. The pid separates processes, the counter
    // separates cases inside one.
    return "tinyrpc_log_test_" + std::to_string(tinyrpc::test::process_id()) + "_" +
           std::to_string(counter.fetch_add(1)) + ".log";
}

std::string read_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

std::size_t count_lines(const std::string& text) {
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

TEST(LogQueueTest, PushFailsWhenFullAndRecoversAfterPop) {
    LogQueue queue(64);
    EXPECT_EQ(queue.capacity(), 64U);
    for (int index = 0; index < 64; ++index) {
        EXPECT_TRUE(queue.try_push(std::string("record\n")));
    }
    EXPECT_FALSE(queue.try_push(std::string("overflow\n")));

    std::string text;
    ASSERT_TRUE(queue.try_pop(text));
    EXPECT_EQ(text, "record\n");
    EXPECT_TRUE(queue.try_push(std::string("overflow\n")));

    std::size_t popped = 1;  // already popped one record before the re-push
    while (queue.try_pop(text)) {
        ++popped;
    }
    EXPECT_EQ(popped, 65U);
}

TEST(LogTest, FiltersBelowConfiguredLevel) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(256);
    ASSERT_TRUE(logger.set_file(path).has_value());
    logger.set_level(Level::WARN);
    ASSERT_TRUE(logger.start().has_value());

    logger.log(Level::DEBUG, __FILE__, __LINE__, "debug-line");
    logger.log(Level::INFO, __FILE__, __LINE__, "info-line");
    logger.log(Level::ERR, __FILE__, __LINE__, "error-line");
    logger.stop();

    const std::string content = read_file(path);
    EXPECT_EQ(content.find("debug-line"), std::string::npos);
    EXPECT_EQ(content.find("info-line"), std::string::npos);
    EXPECT_NE(content.find("error-line"), std::string::npos);
    std::remove(path.c_str());
}

TEST(LogTest, FormatsLevelThreadFileAndMessage) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(256);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::INFO, "unit_test.cpp", 42, "hello world");
    logger.stop();

    const std::string content = read_file(path);
    EXPECT_NE(content.find(" [INFO ] tid="), std::string::npos);
    EXPECT_NE(content.find("unit_test.cpp:42 hello world\n"), std::string::npos);
    EXPECT_EQ(count_lines(content), 1U);
    std::remove(path.c_str());
}

TEST(LogTest, FlushMakesRecordsVisibleWhileRunning) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(256);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::INFO, __FILE__, __LINE__, "before-flush");
    logger.flush();

    EXPECT_NE(read_file(path).find("before-flush"), std::string::npos);
    logger.stop();
    std::remove(path.c_str());
}

TEST(LogTest, StopDrainsQueuedRecords) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(128);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());
    for (int index = 0; index < 1000; ++index) {
        logger.log(Level::INFO, __FILE__, __LINE__, "queued record");
    }
    logger.stop();

    EXPECT_EQ(count_lines(read_file(path)), 1000U);
    EXPECT_EQ(logger.dropped_count(), 0U);
    std::remove(path.c_str());
}

TEST(LogTest, ConcurrentProducersLoseNothing) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(256);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());

    static constexpr int THREAD_COUNT = 4;
    static constexpr int RECORDS_PER_THREAD = 250;
    std::atomic<bool> go{false};
    std::vector<std::thread> producers;
    producers.reserve(THREAD_COUNT);
    for (int worker = 0; worker < THREAD_COUNT; ++worker) {
        producers.emplace_back([&logger, &go, worker] {
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            for (int index = 0; index < RECORDS_PER_THREAD; ++index) {
                logger.log(Level::INFO, __FILE__, __LINE__, "worker record");
                (void)worker;
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (std::thread& producer : producers) {
        producer.join();
    }
    logger.stop();

    EXPECT_EQ(count_lines(read_file(path)),
              static_cast<std::size_t>(THREAD_COUNT * RECORDS_PER_THREAD));
    std::remove(path.c_str());
}

TEST(LogTest, RestartAfterStopKeepsWorking) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::INFO, __FILE__, __LINE__, "first-run");
    logger.stop();
    EXPECT_FALSE(logger.running());

    ASSERT_TRUE(logger.start().has_value());
    EXPECT_TRUE(logger.running());
    logger.log(Level::INFO, __FILE__, __LINE__, "second-run");
    logger.stop();

    const std::string content = read_file(path);
    EXPECT_NE(content.find("first-run"), std::string::npos);
    EXPECT_NE(content.find("second-run"), std::string::npos);
    std::remove(path.c_str());
}

TEST(LogTest, RejectsUnopenableSink) {
    AsyncLogger logger(64);
    const auto result = logger.set_file("/proc/tinyrpc/does/not/exist.log");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LOG_SINK_OPEN_FAILED);
}

TEST(LogTest, TruncatesOversizedMessages) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path).has_value());
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::INFO, __FILE__, __LINE__,
               std::string(tinyrpc::LOG_MAX_MESSAGE_LENGTH * 4, 'x'));
    logger.stop();

    const std::string content = read_file(path);
    const std::size_t newline = content.find('\n');
    ASSERT_NE(newline, std::string::npos);
    EXPECT_LE(newline, tinyrpc::LOG_MAX_MESSAGE_LENGTH + 128);
    std::remove(path.c_str());
}

TEST(LogTest, OffLevelSuppressesEverything) {
    const std::string path = next_path();
    std::remove(path.c_str());

    AsyncLogger logger(64);
    ASSERT_TRUE(logger.set_file(path).has_value());
    logger.set_level(Level::OFF);
    ASSERT_TRUE(logger.start().has_value());
    logger.log(Level::FATAL, __FILE__, __LINE__, "should not appear");
    logger.stop();

    EXPECT_TRUE(read_file(path).empty());
    std::remove(path.c_str());
}

}  // namespace
