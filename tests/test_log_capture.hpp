#ifndef TINYRPC_TESTS_TEST_LOG_CAPTURE_HPP
#define TINYRPC_TESTS_TEST_LOG_CAPTURE_HPP

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::test {

// Points the process logger at a file for this object's lifetime and puts it back on stderr when
// the object dies -- including when an assertion fails. That is the reason it is a guard and not
// a pair of calls around the body of the test: a fatal assertion returns from the test body, so
// a hand-written restore never runs and every later test writes into a file this one deleted.
class LogSinkGuard {
public:
    explicit LogSinkGuard(const std::string& tag) : level_(log::logger().level()) {
        static int counter = 0;
        std::error_code ignored;
        path_ = std::filesystem::temp_directory_path() /
                ("tinyrpc-capture-" + tag + "-" + std::to_string(++counter) + ".log");
        std::filesystem::remove(path_, ignored);
        if (!log::logger().set_file(path_.string()).has_value()) {
            path_.clear();
        }
    }

    ~LogSinkGuard() {
        // Drain the queue into the file before the sink changes: a record accepted while the file
        // was current is written by the logger thread, which would otherwise write it to stderr
        // after this guard put the sink back -- the line would escape the capture and land in the
        // next test's output.
        log::logger().flush();
        log::logger().set_console();
        log::logger().set_level(level_);
        std::error_code ignored;
        if (!path_.empty()) {
            std::filesystem::remove(path_, ignored);
        }
    }

    LogSinkGuard(const LogSinkGuard&) = delete;
    LogSinkGuard& operator=(const LogSinkGuard&) = delete;
    LogSinkGuard(LogSinkGuard&&) = delete;
    LogSinkGuard& operator=(LogSinkGuard&&) = delete;

    bool ok() const noexcept { return !path_.empty(); }

    const std::filesystem::path& path() const noexcept { return path_; }

    // Everything the logger has written so far. The flush comes first so an asynchronous sink
    // has caught up with records already accepted.
    std::string text() {
        log::logger().flush();
        std::ifstream input(path_, std::ios::binary);
        std::ostringstream buffer;
        buffer << input.rdbuf();
        return buffer.str();
    }

private:
    std::filesystem::path path_;
    log::Level level_;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_TEST_LOG_CAPTURE_HPP
