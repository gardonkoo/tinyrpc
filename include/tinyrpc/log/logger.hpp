#ifndef TINYRPC_LOG_LOGGER_HPP
#define TINYRPC_LOG_LOGGER_HPP

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/rotating_file_sink.hpp"
#include "tinyrpc/util/internal/mpsc_queue.hpp"

namespace tinyrpc::log {

// Severity of one log record, ordered from most to least verbose.
enum class Level : std::uint8_t {
    TRACE,
    DEBUG,
    INFO,
    WARN,
    ERR,
    FATAL,
    OFF,
};

inline const char* level_name(Level level) noexcept {
    switch (level) {
        case Level::TRACE:
            return "TRACE";
        case Level::DEBUG:
            return "DEBUG";
        case Level::INFO:
            return "INFO";
        case Level::WARN:
            return "WARN";
        case Level::ERR:
            return "ERROR";
        case Level::FATAL:
            return "FATAL";
        case Level::OFF:
            return "OFF";
    }
    return "OFF";
}

namespace detail {

inline unsigned long long current_thread_token() noexcept {
    return static_cast<unsigned long long>(
        std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

// Writes "YYYY-MM-DD HH:MM:SS.mmm" from the local time zone into buffer.
inline void format_timestamp(std::chrono::system_clock::time_point now, char* buffer,
                             std::size_t size) noexcept {
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    const auto milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() %
        1000;
    std::snprintf(buffer, size, "%04d-%02d-%02d %02d:%02d:%02d.%03d", local.tm_year + 1900,
                  local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<int>(milliseconds));
}

// True on a thread that must never wait for the log writer - a reactor dispatching IO, where
// one slow disk would stall every connection that thread serves.
//
// The flag is the log layer's own and the network layer publishes it, so log/ keeps no
// dependency on net/: a thread announces that it cannot block, instead of the logger asking
// who the caller is.
// Milliseconds that never run backwards: what a reporting window is measured in.
inline std::uint64_t steady_milliseconds() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

inline bool& thread_must_not_block_flag() noexcept {
    static thread_local bool flag = false;
    return flag;
}

inline bool thread_must_not_block() noexcept {
    return thread_must_not_block_flag();
}

inline void set_thread_must_not_block(bool value) noexcept {
    thread_must_not_block_flag() = value;
}

}  // namespace detail

// Queue used by the logger; also exercised directly by the unit tests.
using LogQueue = ::tinyrpc::util::internal::MpscQueue<std::string>;

// Lightweight asynchronous logger.
//
// One background thread drains a bounded lock-free queue and writes batches to
// the configured sink (stderr by default, or a file). Levels are atomic and can
// be changed while running. Before start() and after stop() records are written
// synchronously, so a logger is never silently lossy outside its active window.
class AsyncLogger {
public:
    explicit AsyncLogger(std::size_t capacity = LOG_RING_BUFFER_CAPACITY)
        : queue_(capacity), capacity_(queue_.capacity()) {}

    ~AsyncLogger() { stop(); }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;

    Expected<void> start() {
        if (running_.load(std::memory_order_acquire)) {
            return make_ok();
        }
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            stop_requested_.store(false, std::memory_order_release);
            queue_size_.store(0, std::memory_order_relaxed);
            submitted_.store(0, std::memory_order_relaxed);
            written_.store(0, std::memory_order_relaxed);
            dropped_.store(0, std::memory_order_relaxed);
        }
        running_.store(true, std::memory_order_release);
        worker_ = std::thread(&AsyncLogger::run, this);
        return make_ok();
    }

    void stop() {
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            flush_sink();
            return;
        }
        {
            std::lock_guard<std::mutex> lock(wait_mutex_);
            stop_requested_.store(true, std::memory_order_release);
        }
        wake_consumer();
        if (worker_.joinable()) {
            worker_.join();
        }
        flush_sink();
    }

    bool running() const noexcept { return running_.load(std::memory_order_acquire); }

    void set_level(Level level) noexcept { level_.store(level, std::memory_order_relaxed); }

    Level level() const noexcept { return level_.load(std::memory_order_relaxed); }

    bool enabled(Level level) const noexcept {
        if (level == Level::OFF) {
            return false;
        }
        const auto current = level_.load(std::memory_order_relaxed);
        return static_cast<std::uint8_t>(level) >= static_cast<std::uint8_t>(current);
    }

    // Redirects output to path (append). Returns an error when the file cannot
    // be opened; the previous sink stays active in that case. The history beside
    // the file is the sink's business, and `policy` is how a caller says how much
    // of it to keep.
    Expected<void> set_file(const std::string& path, LogFilePolicy policy = {}) {
        auto sink = std::make_unique<RotatingFileSink>(path, policy);
        if (!sink->open().has_value()) {
            return ErrorCode::LOG_SINK_OPEN_FAILED;
        }
        std::lock_guard<std::mutex> lock(write_mutex_);
        file_sink_ = std::move(sink);
        return make_ok();
    }

    void set_console() noexcept {
        std::lock_guard<std::mutex> lock(write_mutex_);
        file_sink_.reset();
    }

    void log(Level level, const char* file, int line, std::string_view message) {
        if (!enabled(level)) {
            return;
        }
        char timestamp[96];
        detail::format_timestamp(std::chrono::system_clock::now(), timestamp, sizeof(timestamp));

        char level_text[6];
        std::snprintf(level_text, sizeof(level_text), "%-5s", level_name(level));

        std::string record;
        record.reserve(LOG_MAX_MESSAGE_LENGTH + 96);
        record.append(timestamp);
        record.append(" [");
        record.append(level_text);
        record.append("] tid=");
        record.append(std::to_string(detail::current_thread_token()));
        record.push_back(' ');
        record.append(file == nullptr ? "?" : file);
        record.push_back(':');
        record.append(std::to_string(line));
        record.push_back(' ');
        if (message.size() > LOG_MAX_MESSAGE_LENGTH) {
            message = message.substr(0, LOG_MAX_MESSAGE_LENGTH);
        }
        record.append(message);
        record.push_back('\n');

        emit(std::move(record));
    }

    void logf(Level level, const char* file, int line, const char* format, ...) {
        if (!enabled(level) || format == nullptr) {
            return;
        }
        char buffer[LOG_MAX_MESSAGE_LENGTH + 1];
        va_list arguments;
        va_start(arguments, format);
        const int length = std::vsnprintf(buffer, sizeof(buffer), format, arguments);
        va_end(arguments);
        const std::size_t size =
            length <= 0 ? std::size_t{0}
                        : std::min(static_cast<std::size_t>(length), LOG_MAX_MESSAGE_LENGTH);
        log(level, file, line, std::string_view(buffer, size));
    }

    // Blocks until every record accepted so far has been written.
    void flush() {
        if (!running_.load(std::memory_order_acquire)) {
            flush_sink();
            return;
        }
        std::unique_lock<std::mutex> lock(wait_mutex_);
        const std::uint64_t target = submitted_.load(std::memory_order_acquire);
        flush_cv_.wait_for(lock, std::chrono::seconds(5), [this, target] {
            return written_.load(std::memory_order_acquire) +
                       dropped_.load(std::memory_order_acquire) >=
                   target;
        });
        lock.unlock();
        flush_sink();
    }

    std::uint64_t written_count() const noexcept {
        return written_.load(std::memory_order_relaxed);
    }

    std::uint64_t dropped_count() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

    // Sweeps the file sink's age limits now: rotates the live file when it is older than the
    // policy allows and drops the generations that are. The writer loop does this on every wake
    // that had nothing to write, so a quiet log moves its history by itself; a caller that wants
    // the sweep at a moment of its choosing asks for it here.
    void maybe_age() {
        std::lock_guard<std::mutex> lock(write_mutex_);
        if (file_sink_ == nullptr) {
            return;
        }
        file_sink_->maybe_age();
        report_file_failures_locked();
    }

private:
    void emit(std::string&& record) {
        if (!running_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lock(write_mutex_);
            write_locked(record.data(), record.size());
            return;
        }

        while (!queue_.try_push(std::move(record))) {
            if (detail::thread_must_not_block()) {
                // Refuse rather than wait: the caller is a reactor, and parking it until the
                // writer catches up turns a full disk into a stalled event loop. The drop is
                // counted, so a flood shows up in dropped_count() instead of vanishing.
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::unique_lock<std::mutex> lock(wait_mutex_);
            space_cv_.wait_for(lock, std::chrono::milliseconds(LOG_FLUSH_INTERVAL_MS), [this] {
                return !running_.load(std::memory_order_acquire) ||
                       queue_size_.load(std::memory_order_relaxed) < capacity_;
            });
            if (!running_.load(std::memory_order_acquire)) {
                lock.unlock();
                std::lock_guard<std::mutex> sink_lock(write_mutex_);
                // NOLINTNEXTLINE(bugprone-use-after-move)
                write_locked(record.data(), record.size());
                return;
            }
        }
        queue_size_.fetch_add(1, std::memory_order_relaxed);
        submitted_.fetch_add(1, std::memory_order_relaxed);
        cv_.notify_one();
    }

    void run() {
        std::string line;
        std::string batch;
        std::unique_lock<std::mutex> lock(wait_mutex_);
        for (;;) {
            batch.clear();
            std::size_t count = 0;
            while (count < LOG_BATCH_FLUSH_COUNT && queue_.try_pop(line)) {
                batch.append(line);
                ++count;
            }
            if (count != 0) {
                queue_size_.fetch_sub(count, std::memory_order_relaxed);
                space_cv_.notify_all();
                lock.unlock();
                write_batch(batch);
                lock.lock();
                written_.fetch_add(count, std::memory_order_relaxed);
                flush_cv_.notify_all();
                continue;
            }
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            cv_.wait_for(lock, std::chrono::milliseconds(LOG_FLUSH_INTERVAL_MS), [this] {
                return stop_requested_.load(std::memory_order_acquire) ||
                       queue_size_.load(std::memory_order_relaxed) != 0;
            });
            if (queue_size_.load(std::memory_order_relaxed) == 0) {
                lock.unlock();
                flush_sink();
                // The one moment a log has no work: everything queued is written, so this is
                // where a file that is old rather than full gets moved.
                maybe_age();
                lock.lock();
            }
        }
        lock.unlock();

        // Drain whatever reached the queue between the last pop and shutdown.
        batch.clear();
        std::size_t drained = 0;
        while (queue_.try_pop(line)) {
            batch.append(line);
            ++drained;
        }
        if (drained != 0) {
            queue_size_.fetch_sub(drained, std::memory_order_relaxed);
            write_batch(batch);
            std::lock_guard<std::mutex> guard(wait_mutex_);
            written_.fetch_add(drained, std::memory_order_relaxed);
            flush_cv_.notify_all();
        }
        flush_sink();
    }

    void wake_consumer() {
        cv_.notify_all();
        space_cv_.notify_all();
    }

    void write_batch(const std::string& batch) {
        std::lock_guard<std::mutex> lock(write_mutex_);
        write_locked(batch.data(), batch.size());
    }

    void write_locked(const char* data, std::size_t size) {
        if (file_sink_ != nullptr) {
            // The sink rotates on a batch boundary and counts what it could not
            // write; a record it refuses is a dropped record, never a stalled
            // caller.
            if (!file_sink_->write(std::string_view(data, size))) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
        if (console_ == nullptr) {
            return;
        }
        const std::size_t written = std::fwrite(data, 1, size, console_);
        if (written != size) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void flush_sink() {
        std::lock_guard<std::mutex> lock(write_mutex_);
        if (file_sink_ != nullptr) {
            file_sink_->flush();
        }
        if (console_ != nullptr) {
            std::fflush(console_);
        }
    }

    // One line per window about a history that cannot be kept. The numbers are cumulative, so the
    // line repeats the total rather than a delta, and is written straight to the sink: this runs
    // on the writer thread's idle wake, where pushing a record onto the queue would wait on a
    // consumer that is the caller itself.
    void report_file_failures_locked() {
        if (file_sink_ == nullptr || !enabled(Level::WARN)) {
            return;
        }
        const std::uint64_t history = file_sink_->history_failures();
        const std::uint64_t compression = file_sink_->compression_failures();
        if (history == reported_history_failures_ &&
            compression == reported_compression_failures_) {
            return;
        }
        const std::uint64_t now = detail::steady_milliseconds();
        if (last_failure_report_ms_ != 0 &&
            now - last_failure_report_ms_ < DIAGNOSTIC_LOG_INTERVAL_MS) {
            return;
        }
        reported_history_failures_ = history;
        reported_compression_failures_ = compression;
        last_failure_report_ms_ = now;

        char timestamp[96];
        detail::format_timestamp(std::chrono::system_clock::now(), timestamp, sizeof(timestamp));
        char message[LOG_MAX_MESSAGE_LENGTH + 1];
        std::snprintf(message, sizeof(message),
                      "log file: %llu history step(s) could not be done and %llu generation(s) "
                      "could not be compressed; writes keep landing and the sweep retries",
                      static_cast<unsigned long long>(history),
                      static_cast<unsigned long long>(compression));
        std::string record;
        record.reserve(LOG_MAX_MESSAGE_LENGTH + 96);
        record.append(timestamp);
        record.append(" [WARN ] tid=");
        record.append(std::to_string(detail::current_thread_token()));
        record.push_back(' ');
        record.append(__FILE__);
        record.push_back(':');
        record.append(std::to_string(__LINE__));
        record.push_back(' ');
        record.append(message);
        record.push_back('\n');
        write_locked(record.data(), record.size());
    }

    LogQueue queue_;
    std::size_t capacity_;
    std::atomic<Level> level_{Level::INFO};
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::size_t> queue_size_{0};
    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> written_{0};
    std::atomic<std::uint64_t> dropped_{0};

    std::thread worker_;
    std::mutex wait_mutex_;
    std::condition_variable cv_;
    std::condition_variable space_cv_;
    std::condition_variable flush_cv_;

    std::mutex write_mutex_;
    // The console is never owned and never rotates, so it stays a plain stream; the
    // file sink owns its own history and outlives a rotation.
    std::FILE* console_ = stderr;
    std::unique_ptr<RotatingFileSink> file_sink_;
    // What the last failure line already said. Zero on both is "nothing has been reported yet",
    // which is also why a first failure is never held back by the window.
    std::uint64_t reported_history_failures_ = 0;
    std::uint64_t reported_compression_failures_ = 0;
    std::uint64_t last_failure_report_ms_ = 0;
};

// Process wide logger. Intentionally never destroyed: worker threads and static
// destructors may still log during shutdown.
inline AsyncLogger& logger() {
    static AsyncLogger* instance = [] {
        AsyncLogger* created = new AsyncLogger();
        (void)created->start();
        return created;
    }();
    return *instance;
}

}  // namespace tinyrpc::log

#ifndef TINYRPC_LOG_DISABLE
#define TINYRPC_LOG_AT(level, ...)                                                     \
    do {                                                                               \
        ::tinyrpc::log::AsyncLogger& tinyrpc_log_instance_ = ::tinyrpc::log::logger(); \
        if (tinyrpc_log_instance_.enabled(level)) {                                    \
            tinyrpc_log_instance_.logf(level, __FILE__, __LINE__, __VA_ARGS__);        \
        }                                                                              \
    } while (false)

#define TINYRPC_LOG_TRACE(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::TRACE, __VA_ARGS__)
#define TINYRPC_LOG_DEBUG(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::DEBUG, __VA_ARGS__)
#define TINYRPC_LOG_INFO(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::INFO, __VA_ARGS__)
#define TINYRPC_LOG_WARN(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::WARN, __VA_ARGS__)
#define TINYRPC_LOG_ERROR(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::ERR, __VA_ARGS__)
#define TINYRPC_LOG_FATAL(...) TINYRPC_LOG_AT(::tinyrpc::log::Level::FATAL, __VA_ARGS__)
#else
#define TINYRPC_LOG_TRACE(...) ((void)0)
#define TINYRPC_LOG_DEBUG(...) ((void)0)
#define TINYRPC_LOG_INFO(...) ((void)0)
#define TINYRPC_LOG_WARN(...) ((void)0)
#define TINYRPC_LOG_ERROR(...) ((void)0)
#define TINYRPC_LOG_FATAL(...) ((void)0)
#endif

#endif  // TINYRPC_LOG_LOGGER_HPP
