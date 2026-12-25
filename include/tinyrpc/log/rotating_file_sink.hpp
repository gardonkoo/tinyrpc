#ifndef TINYRPC_LOG_ROTATING_FILE_SINK_HPP
#define TINYRPC_LOG_ROTATING_FILE_SINK_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/internal/rotating_file.hpp"

namespace tinyrpc::log {

// How much history a log file keeps: one file's size, and how many files there are.
//
// Counted rather than aged on purpose. A sink inside a header only library owns no timer, so
// `max_age` would only be checked when the next rotation happens -- which the count bound
// already covers -- and it would look like a promise nothing keeps. Compression is the same
// argument from the other side: a diagnostic writer is the process least able to afford CPU
// for it, and the deployer already has a logrotate that can gzip and age out by date.
struct LogFilePolicy {
    // The size the live file may reach: a batch that would push it past this rotates first, so
    // a file overshoots by at most one batch. A batch larger than this is still written whole
    // into a fresh file rather than rotating once per record.
    std::size_t max_bytes = LOG_MAX_FILE_SIZE;
    // The live file plus its numbered history, `.1 .. .max_files-1`. One keeps no history.
    std::uint32_t max_files = LOG_MAX_FILES;
    // A generation older than this is dropped, and a live file that old is rotated even when it
    // is nowhere near `max_bytes`. That second half is what makes a quiet service's history move
    // at all: a service writing a line a day never fills a page, so a size bound alone would keep
    // the same file, and the same history, until the process ended. Zero keeps generations by
    // count alone.
    std::chrono::seconds max_age{0};
};

// The file a diagnostic log writes to, with numbered generations beside it.
//
// The mechanics are util::internal::LiveFile's and numbered_path's, the same ones the audit
// trail uses; what lives here is the policy a log makes and an audit trail does not. A rotation
// happens on a batch boundary, so no line is ever cut in half. A write that cannot land is
// counted rather than retried: a full disk must not turn logging into a second failure. And a
// generation that could not be moved costs the log the answer to that one write and nothing
// else -- the bytes are still in the live file, which is the difference between a diagnostic
// that lost a rotation and an audit trail that lost evidence.
//
// Ages are the files' own last write, read back from the filesystem. That stamp is what a
// logrotate rule means by "daily", and it needs no injected clock here: a caller holding a clock
// can set a file's time instead, which is exactly what the tests do.
//
// Not thread safe: the caller is the single write path and already serializes (AsyncLogger
// holds its write mutex across write()).
class RotatingFileSink {
public:
    explicit RotatingFileSink(std::string path, LogFilePolicy policy = {})
        : path_(std::move(path)), policy_(policy), live_(path_) {
        if (policy_.max_bytes == 0) {
            policy_.max_bytes = 1;
        }
        if (policy_.max_files == 0) {
            policy_.max_files = 1;
        }
    }

    RotatingFileSink(const RotatingFileSink&) = delete;
    RotatingFileSink& operator=(const RotatingFileSink&) = delete;

    ~RotatingFileSink() { live_.close(); }

    // Opens the live path for appending, continuing the size the file already has, and drops a
    // history an earlier run left longer than this policy allows. Returns
    // LOG_SINK_OPEN_FAILED when the file cannot be opened.
    Expected<void> open() {
        if (!live_.open()) {
            return ErrorCode::LOG_SINK_OPEN_FAILED;
        }
        trim_history();
        return make_ok();
    }

    bool is_open() const noexcept { return live_.is_open(); }

    void close() { live_.close(); }

    const std::string& path() const noexcept { return path_; }

    std::size_t bytes() const noexcept { return live_.bytes(); }

    // One batch, or one record when the logger is not running. False when the batch did not
    // land, which the caller reports as a dropped record.
    bool write(std::string_view block) {
        if (block.empty()) {
            return true;
        }
        if (!live_.is_open()) {
            // Nothing can land while the file is closed, and pretending otherwise would leave
            // the count a silent lie.
            ++dropped_;
            return false;
        }
        if (live_.bytes() != 0 && live_.bytes() + block.size() > policy_.max_bytes) {
            rotate();
        }
        if (!live_.append(block)) {
            ++dropped_;
            return false;
        }
        (void)live_.flush();
        return true;
    }

    void flush() { (void)live_.flush(); }

    // Batches this sink refused because they could not be written: a full disk, or a live file
    // that is not open. Counted here so a caller using the sink directly sees the same number
    // AsyncLogger reports as its dropped count.
    std::uint64_t dropped() const noexcept { return dropped_; }

    std::uint32_t rotations() const noexcept { return rotations_; }

    // Rotates the live file and drops generations older than `max_age`, both judged by the file's
    // own last write. A no-op when `max_age` is zero. AsyncLogger calls this on every wake that
    // had nothing to write, so a quiet log still moves at the granularity of the flush interval;
    // a caller using the sink directly calls it when it likes.
    void maybe_age() {
        if (policy_.max_age.count() <= 0) {
            return;
        }
        const auto now = std::filesystem::file_time_type::clock::now();
        if (live_.is_open() && live_.bytes() != 0 && file_older_than(path_, now)) {
            rotate();
        }
        prune_aged(now);
    }

private:
    void rotate() {
        ++rotations_;
        if (policy_.max_files <= 1) {
            (void)live_.roll_to(std::string_view{});
            trim_history();
            return;
        }
        util::internal::shift_numbered_history(path_, policy_.max_files);
        (void)live_.roll_to(util::internal::numbered_path(path_, 1));
        trim_history();
    }

    // Drops the generations above the count this policy keeps. They are what an operator
    // lowering `max_files` leaves behind, and a rotation only ever reaches below `max_files`,
    // so without this they would stay on disk for good.
    void trim_history() { util::internal::drop_numbered_tail(path_, policy_.max_files); }

    bool file_older_than(const std::string& file, std::filesystem::file_time_type now) const {
        std::error_code error;
        const auto stamp = std::filesystem::last_write_time(file, error);
        if (error) {
            // Not there, or not readable. It cannot be shown to be old, and dropping a file on
            // the strength of a failed stat is the one thing a log must not do.
            return false;
        }
        return now - stamp >= policy_.max_age;
    }

    // Generations run newest to oldest as the index grows, so age pruning only has to walk up
    // from the oldest: the first generation that is young stops it, because everything below is
    // younger still. A hole stops it too, which keeps the answer on the conservative side.
    void prune_aged(std::filesystem::file_time_type now) {
        for (std::uint32_t index = policy_.max_files - 1; index > 0; --index) {
            const std::string generation = util::internal::numbered_path(path_, index);
            if (!file_older_than(generation, now) || std::remove(generation.c_str()) != 0) {
                return;
            }
        }
    }

    std::string path_;
    LogFilePolicy policy_;
    util::internal::LiveFile live_;
    std::uint64_t dropped_ = 0;
    std::uint32_t rotations_ = 0;
};

}  // namespace tinyrpc::log

#endif  // TINYRPC_LOG_ROTATING_FILE_SINK_HPP
