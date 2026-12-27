#ifndef TINYRPC_UTIL_INTERNAL_ROTATING_FILE_HPP
#define TINYRPC_UTIL_INTERNAL_ROTATING_FILE_HPP

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace tinyrpc::util::internal {

// The file a rotation scheme appends to, and the shift of a numbered history beside it.
//
// No policy lives here, on purpose: no size limit, no generation count, no durability rule,
// no sequence numbers, no counters and no lock. Two sinks with opposite promises share these
// mechanics and nothing else -- an audit trail that must not lose a line flushes and syncs on
// every record, a diagnostic log may drop under pressure and compress what it keeps -- and a
// promise belongs to the sink that makes it, not to the file it makes it about.
//
// Not thread safe by design: both callers already serialize writes under their own lock, and
// a second one here would only hide which lock protects the file.
class LiveFile {
public:
    explicit LiveFile(std::string path) : path_(std::move(path)) {}

    LiveFile(const LiveFile&) = delete;
    LiveFile& operator=(const LiveFile&) = delete;

    ~LiveFile() { close(); }

    // Opens the path for appending, or returns false when it cannot. Bytes already in the file
    // are what the size reports, so a rotated-in file or a restart continues the same count
    // rather than starting from zero and rotating early.
    bool open() {
        close();
        file_ = std::fopen(path_.c_str(), "ab");
        if (file_ == nullptr) {
            return false;
        }
        // In append mode ftell() can report 0 before the first write on some runtimes
        // (UCRT), so seek to the end: a count that started at zero would rotate an
        // existing file early, and the count is what the caller's policy decides on.
        if (std::fseek(file_, 0, SEEK_END) != 0) {
            std::fclose(file_);
            file_ = nullptr;
            return false;
        }
        const long position = std::ftell(file_);
        bytes_ = position > 0 ? static_cast<std::size_t>(position) : 0;
        return true;
    }

    bool is_open() const noexcept { return file_ != nullptr; }

    std::size_t bytes() const noexcept { return bytes_; }

    const std::string& path() const noexcept { return path_; }

    // One write of one block. False when the file is not open or the write was short; a short
    // write leaves the count where it was, because the caller's next decision should be made on
    // what it believes it has written rather than on a number that counts a torn line.
    bool append(std::string_view block) {
        if (file_ == nullptr) {
            return false;
        }
        if (std::fwrite(block.data(), 1, block.size(), file_) != block.size()) {
            return false;
        }
        bytes_ += block.size();
        return true;
    }

    // Hands what has been written to the kernel. Cheap, and what "the file has the line" means
    // at process level.
    bool flush() { return file_ != nullptr && std::fflush(file_) == 0; }

    // Hands it to the device, which is what survives the machine rather than the process.
    bool sync() {
        if (file_ == nullptr || std::fflush(file_) != 0) {
            return false;
        }
#if defined(_WIN32) && !defined(__CYGWIN__)
        return ::_commit(::_fileno(file_)) == 0;
#else
        return ::fsync(::fileno(file_)) == 0;
#endif
    }

    void close() {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        bytes_ = 0;
    }

    // Closes the live file, moves it to `destination` -- or removes it when `destination` is
    // empty -- and opens the live path again. The bool is "the roll was clean": false when the
    // move failed or the file could not be reopened. A failed move leaves the live file where it
    // was and reopens it, so no bytes are lost and the answer is the only report that the
    // generation did not land; a failed reopen leaves the handle closed, and the caller decides
    // what that costs.
    bool roll_to(std::string_view destination) {
        close();
        bool moved = false;
        if (destination.empty()) {
            moved = std::remove(path_.c_str()) == 0;
        } else {
            moved = std::rename(path_.c_str(), std::string(destination).c_str()) == 0;
        }
        const bool reopened = open();
        return moved && reopened;
    }

private:
    std::string path_;
    std::FILE* file_ = nullptr;
    std::size_t bytes_ = 0;
};

// Where generation `index` of a numbered history lives: `<path>.<index><suffix>`. The suffix is
// the one the content carries -- a compressed generation says so in its name -- and it is empty
// for a history written in the clear, which is the audit trail and the log's default.
inline std::string numbered_path(std::string_view path, std::uint32_t index,
                                 std::string_view suffix = {}) {
    std::string out(path);
    out.push_back('.');
    out += std::to_string(index);
    out.append(suffix);
    return out;
}

// Makes room for a new `.1` in a history that keeps `files` files in total: `.files - 1` is
// removed and everything older than `.1` moves up by one. The live path is not touched, so the
// caller rolls it into `.1` afterwards -- which is the order that never leaves a hole where the
// live file used to be.
//
// Returns the steps that did not happen for a reason other than "there was nothing there": a
// name that could not be removed, a rename the volume refused. A missing source is how the shift
// finds the end of a history that has not filled up yet, so it is not a failure -- counting it
// would report a problem on every rotation of a young log.
inline std::uint32_t shift_numbered_history(std::string_view path, std::uint32_t files,
                                            std::string_view suffix = {}) {
    if (files <= 1) {
        return 0;
    }
    std::uint32_t failures = 0;
    if (std::remove(numbered_path(path, files - 1, suffix).c_str()) != 0 && errno != ENOENT) {
        ++failures;
    }
    for (std::uint32_t index = files - 1; index > 1; --index) {
        if (std::rename(numbered_path(path, index - 1, suffix).c_str(),
                        numbered_path(path, index, suffix).c_str()) != 0 &&
            errno != ENOENT) {
            ++failures;
        }
    }
    return failures;
}

// Caps a numbered history at `files`: whatever sits at `.files` and above is removed. That is
// what an operator lowering the count leaves behind, and what a rotation from then on never
// reaches, because a rotation only ever looks below `.files`. Removal stops at the first number
// that is not there, so the cost is the tail that exists rather than a directory scan; the probe
// limit only bounds a directory somebody else filled with our names.
//
// Returns 1 when a name was there and could not be removed, 0 otherwise. A name that is not
// there ends the walk and is not a failure: that is how the end of the tail is found, and a
// history that switches to compression probes the plain names once expecting to find none.
inline std::uint32_t drop_numbered_tail(std::string_view path, std::uint32_t files,
                                        std::string_view suffix = {}) {
    constexpr std::uint32_t PROBE_LIMIT = 64;
    const std::uint32_t first = files == 0 ? 1 : files;
    for (std::uint32_t index = first; index < first + PROBE_LIMIT; ++index) {
        if (std::remove(numbered_path(path, index, suffix).c_str()) == 0) {
            continue;
        }
        return errno == ENOENT ? 0 : 1;
    }
    return 0;
}

}  // namespace tinyrpc::util::internal

#endif  // TINYRPC_UTIL_INTERNAL_ROTATING_FILE_HPP
