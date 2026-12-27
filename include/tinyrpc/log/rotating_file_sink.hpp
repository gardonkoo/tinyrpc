#ifndef TINYRPC_LOG_ROTATING_FILE_SINK_HPP
#define TINYRPC_LOG_ROTATING_FILE_SINK_HPP

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/internal/rotating_file.hpp"

namespace tinyrpc::log {

// How a log file's history is kept: how big one file may get, how many there are, how old a
// generation may be, and whether generations are compressed.
//
// Every one of these is decided at a rotation, on the thread that writes the log, so none of
// them needs a timer of its own. That thread is the logger's writer while the logger runs, and
// the caller while it does not -- AsyncLogger writes synchronously before start() and after
// stop(), and the caller there may be a reactor. Age is the one bound that needs help from
// outside: a quiet service may not rotate for days, so AsyncLogger's write loop -- which already
// wakes on a flush interval -- asks the sink to check ages on the way past.
struct LogFilePolicy {
    LogFilePolicy() = default;

    // The short form, so that a caller naming the first two or three bounds does not have to
    // spell out the rest. Members keep their defaults for anything left out.
    LogFilePolicy(std::size_t bytes, std::uint32_t files, std::chrono::seconds age = {},
                  std::shared_ptr<const codec::Compressor> codec = {})
        : max_bytes(bytes), max_files(files), max_age(age), compressor(std::move(codec)) {}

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
    // When set, a generation is compressed as it rotates: the plain file the roll just produced
    // is read back, run through this codec and written beside it under the codec's suffix, and
    // only then is the plain one removed. Null, the default, keeps generations in the clear.
    //
    // This costs the whole generation in memory once per rotation, which `max_bytes` bounds, and
    // it runs on the thread that writes the log: the writer while the logger runs, the caller
    // otherwise -- a synchronous line written from a reactor does compress on that reactor. The
    // codec is the same one the frame path uses, so a build without a compression backend simply
    // leaves this null instead of carrying a second implementation.
    std::shared_ptr<const codec::Compressor> compressor;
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
// A rotation that could not land is not retried by the next batch either, because every batch
// would then pay the whole failed shift again: the age sweep retries it, on the wake that has no
// line to write. The steps that did not happen are counted in history_failures() -- a read-only
// volume, a foreign owner, a full disk -- so the log says so instead of quietly keeping no
// history.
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
        : path_(std::move(path)), policy_(std::move(policy)), live_(path_) {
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
        rotation_blocked_ = false;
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
        if (!rotation_blocked_ && live_.bytes() != 0 &&
            live_.bytes() + block.size() > policy_.max_bytes) {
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

    // Rotations that landed: a generation was moved. One the volume refused is not a rotation,
    // and shows up in history_failures() instead.
    std::uint32_t rotations() const noexcept { return rotations_; }

    // Generations this sink compressed, and rotations where compressing one failed. A failed
    // compression leaves the plain generation in place, so it costs disk and not a line.
    std::uint32_t compressed() const noexcept { return compressed_; }

    std::uint32_t compression_failures() const noexcept { return compression_failures_; }

    // Steps of keeping the history that could not be done: a generation that could not be
    // removed or moved, a plain generation a successful compression could not clean up after
    // itself. Cumulative, and what a caller holding the sink directly reads -- AsyncLogger turns
    // a move in this number into one bounded line of its own.
    std::uint64_t history_failures() const noexcept { return history_failures_; }

    // Rotates the live file and drops generations older than `max_age`, both judged by the file's
    // own last write. A no-op when `max_age` is zero. AsyncLogger calls this on every wake that
    // had nothing to write, so a quiet log still moves at the granularity of the flush interval;
    // a caller using the sink directly calls it when it likes.
    void maybe_age() {
        if (rotation_blocked_ && live_.is_open() && live_.bytes() != 0) {
            // The one moment a rotation that could not land is attempted again. The sweep runs
            // when the log has no line to write, so a volume that refuses a rename costs one
            // attempt per sweep instead of one per batch -- which is what the batch path would
            // otherwise pay, the whole failed shift, on every line.
            rotate();
        }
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
    // The suffix a generation carries: the codec's when one is configured, empty otherwise. It is
    // constant for the life of the sink, so a shift and a prune always agree on what the names are.
    std::string_view generation_suffix() const noexcept {
        return policy_.compressor != nullptr ? policy_.compressor->suffix() : std::string_view{};
    }

    void rotate() {
        const std::string_view suffix = generation_suffix();
        if (policy_.max_files <= 1) {
            if (!live_.roll_to(std::string_view{})) {
                ++history_failures_;
                rotation_blocked_ = true;
                return;
            }
            ++rotations_;
            rotation_blocked_ = false;
            trim_history();
            return;
        }
        history_failures_ +=
            util::internal::shift_numbered_history(path_, policy_.max_files, suffix);
        // The roll produces the plain file first, because that is what the live handle becomes;
        // compressing it is a step after the bytes are safely on disk, and if it fails they stay
        // there.
        const std::string plain = util::internal::numbered_path(path_, 1);
        if (!live_.roll_to(plain)) {
            // Nothing moved, so there is no generation to compress and no history to trim, and
            // the live file still holds its bytes. The batch that asked for this rotation lands
            // anyway; the sweep owns the next attempt.
            ++history_failures_;
            rotation_blocked_ = true;
            return;
        }
        ++rotations_;
        rotation_blocked_ = false;
        if (!suffix.empty()) {
            compress_generation(plain, plain + std::string(suffix));
        }
        trim_history();
    }

    void compress_generation(const std::string& plain, const std::string& compressed) {
        std::error_code error;
        const auto size = std::filesystem::file_size(plain, error);
        if (error || size == 0) {
            // Nothing on disk, or nothing in it: an empty generation is not worth a codec call,
            // and the contract refuses an empty input anyway.
            return;
        }
        std::string raw(size, '\0');
        {
            std::ifstream in(plain, std::ios::binary);
            if (!in.read(&raw[0], static_cast<std::streamsize>(size))) {
                ++compression_failures_;
                return;
            }
        }
        Buffer block;
        if (!policy_.compressor->compress(BufferView(std::string_view(raw)), block).has_value()) {
            ++compression_failures_;
            return;
        }
        {
            std::ofstream out(compressed, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(block.view().data()),
                      static_cast<std::streamsize>(block.view().size()));
            if (!out) {
                ++compression_failures_;
                std::filesystem::remove(compressed, error);
                return;
            }
        }
        ++compressed_;
        // Only now, with the compressed block on disk, is the plain generation redundant. A plain
        // file that survives this leaves both copies on disk, which is what the count below
        // says; it is not a compression failure, because the bytes are written and readable.
        std::filesystem::remove(plain, error);
        if (error) {
            ++history_failures_;
        }
    }

    // Drops the generations above the count this policy keeps. They are what an operator
    // lowering `max_files` leaves behind, and a rotation only ever reaches below `max_files`,
    // so without this they would stay on disk for good.
    void trim_history() {
        history_failures_ +=
            util::internal::drop_numbered_tail(path_, policy_.max_files, generation_suffix());
        if (!generation_suffix().empty()) {
            // A history written before this policy started compressing is plain, and a rotation
            // from now on only reaches the compressed names. One probe drops the plain tail; when
            // there is none it finds nothing, which is not a failure and is not counted.
            history_failures_ +=
                util::internal::drop_numbered_tail(path_, policy_.max_files, std::string_view{});
        }
    }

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
            const std::string generation =
                util::internal::numbered_path(path_, index, generation_suffix());
            if (!file_older_than(generation, now)) {
                return;
            }
            if (std::remove(generation.c_str()) != 0) {
                if (errno != ENOENT) {
                    ++history_failures_;
                }
                return;
            }
        }
    }

    std::string path_;
    LogFilePolicy policy_;
    util::internal::LiveFile live_;
    std::uint64_t dropped_ = 0;
    std::uint32_t rotations_ = 0;
    std::uint32_t compressed_ = 0;
    std::uint32_t compression_failures_ = 0;
    std::uint64_t history_failures_ = 0;
    // Set when a rotation was attempted and did not land. While it holds, the batch path appends
    // past `max_bytes` instead of paying the whole failed shift again; maybe_age() clears it by
    // getting a rotation through.
    bool rotation_blocked_ = false;
};

}  // namespace tinyrpc::log

#endif  // TINYRPC_LOG_ROTATING_FILE_SINK_HPP
