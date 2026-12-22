#ifndef TINYRPC_AUDIT_AUDIT_LOG_HPP
#define TINYRPC_AUDIT_AUDIT_LOG_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"

namespace tinyrpc::audit {

// One finished call, or one administrative change, as a sink sees it.
//
// `outcome` is the answer the caller actually got, not what a handler returned: a link
// deeper in the interceptor chain may have refused the call. `scope` is the permission
// the call needed and `detail` is free text a producer may add -- both are empty when
// nothing needed them, and both are bounded by AUDIT_RECORD_MAX_TEXT when written out.
//
// `caller` is who acted: for the admin plane the identity name, for a call the name the
// transport attached. The four fields after it exist because folding them into `caller` or
// `detail` is how "who changed this, from where, under which config" stops being a question
// a reader can answer mechanically: `role` is the role the caller held at the time,
// `token_id` names which of that identity's tokens was presented (empty until the
// credential model carries ids), `peer` is the source address, and `config_version` is the
// configuration version in force when the record was written.
//
// The type lives here rather than in the RPC layer because the admin plane writes audit
// records too, and a plane that had to include the RPC header to log a config change
// would make the dependency direction wrong.
struct Record {
    std::string service;
    std::string method;
    std::string caller;
    std::string role;
    std::string token_id;
    std::string peer;
    std::string config_version;
    std::string scope;
    std::string detail;
    std::uint64_t connection_id = 0;
    std::uint64_t request_id = 0;
    ErrorCode outcome = ErrorCode::OK;
};

// What an audit sink is. A sink is a recording facility, never a policy: nothing it
// returns can change an answer, which is why the return type is void.
using Sink = std::function<void(const Record&)>;

namespace detail {

// Escapes what JSON requires and replaces control bytes, so a caller name or a method
// that arrived from the wire cannot break the line it is written into. The length cap is
// applied here as well: an audit line is a record, not a place to smuggle a payload.
inline std::string text(std::string_view input) {
    std::string output;
    const std::size_t limit =
        input.size() < AUDIT_RECORD_MAX_TEXT ? input.size() : AUDIT_RECORD_MAX_TEXT;
    output.reserve(limit + 2);
    for (std::size_t index = 0; index < limit; ++index) {
        const char character = input[index];
        switch (character) {
            case '"':
                output += "\\\"";
                break;
            case '\\':
                output += "\\\\";
                break;
            case '\n':
                output += "\\n";
                break;
            case '\r':
                output += "\\r";
                break;
            case '\t':
                output += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(character) < 0x20) {
                    output += ' ';
                } else {
                    output += character;
                }
                break;
        }
    }
    return output;
}

}  // namespace detail

// One record as a single JSON line, sequence included. Public because both sinks below
// and the admin endpoint have to produce the same shape, and two copies of a field list
// drift apart the first time a field is added.
inline std::string to_json(std::uint64_t sequence, const Record& record) {
    std::string line;
    line.reserve(160);
    line += "{\"seq\":";
    line += std::to_string(sequence);
    line += ",\"service\":\"";
    line += detail::text(record.service);
    line += "\",\"method\":\"";
    line += detail::text(record.method);
    line += "\",\"caller\":\"";
    line += detail::text(record.caller);
    line += "\",\"role\":\"";
    line += detail::text(record.role);
    line += "\",\"token_id\":\"";
    line += detail::text(record.token_id);
    line += "\",\"peer\":\"";
    line += detail::text(record.peer);
    line += "\",\"config_version\":\"";
    line += detail::text(record.config_version);
    line += "\",\"scope\":\"";
    line += detail::text(record.scope);
    line += "\",\"detail\":\"";
    line += detail::text(record.detail);
    line += "\",\"connection\":";
    line += std::to_string(record.connection_id);
    line += ",\"request\":";
    line += std::to_string(record.request_id);
    line += ",\"outcome\":\"";
    line += std::string(to_string(record.outcome));
    line += "\"}";
    return line;
}

// A bounded in-memory log, which is what GET /admin/audit pages over.
//
// Bounded on purpose: an operator asking "who called this" reads the recent tail, and an
// unbounded buffer is a memory leak with a nice name. When the ring is full the oldest
// record goes, and the count of what went with it is kept so a reader can tell a quiet
// service from a busy one that rolled over.
class RingLog {
public:
    explicit RingLog(std::size_t capacity = AUDIT_RING_CAPACITY)
        : capacity_(capacity == 0 ? 1 : capacity) {}

    // Returns the sequence the record was filed under. Sequences start at 1 and only
    // grow, so `after` in a page request is meaningful across a rollover.
    std::uint64_t append(const Record& record) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t sequence = next_sequence_++;
        entries_.push_back(Entry{sequence, record});
        if (entries_.size() > capacity_) {
            entries_.pop_front();
            ++dropped_;
        }
        return sequence;
    }

    // Records with a sequence strictly greater than `after`, oldest first, at most
    // `limit` of them and never more than one page. `after` of 0 reads from the oldest
    // record the ring still holds.
    std::vector<std::pair<std::uint64_t, Record>> page(std::uint64_t after,
                                                       std::size_t limit) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::size_t capped = std::min(limit, AUDIT_PAGE_MAX_ENTRIES);
        std::vector<std::pair<std::uint64_t, Record>> page;
        page.reserve(capped);
        for (const Entry& entry : entries_) {
            if (entry.sequence <= after) {
                continue;
            }
            page.emplace_back(entry.sequence, entry.record);
        }
        if (page.size() > capped) {
            page.resize(capped);
        }
        return page;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    std::uint64_t next_sequence() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return next_sequence_;
    }

private:
    struct Entry {
        std::uint64_t sequence = 0;
        Record record;
    };

    mutable std::mutex mutex_;
    std::size_t capacity_;
    std::deque<Entry> entries_;
    std::uint64_t next_sequence_ = 1;
    std::uint64_t dropped_ = 0;
};

// An audit log that survives the process: one JSON line per record, rotated by size.
//
// Rotation keeps `max_files` files in total: the live one plus numbered history, oldest
// deleted first. Every line is flushed, because the record of a refused call is worth
// more than the syscall it costs -- an audit buffer that a crash takes with it answers
// the question nobody asked.
//
// A write failure is counted and skipped rather than thrown: losing an audit line must
// not take a call down with it, and the counter is the only honest thing left to report.
class RotatingFile {
public:
    RotatingFile(std::string path, std::size_t max_bytes = AUDIT_FILE_MAX_BYTES,
                 std::uint32_t max_files = AUDIT_FILE_MAX_FILES)
        : path_(std::move(path)),
          max_bytes_(max_bytes == 0 ? 1 : max_bytes),
          max_files_(max_files == 0 ? 1 : max_files) {}

    RotatingFile(const RotatingFile&) = delete;
    RotatingFile& operator=(const RotatingFile&) = delete;

    ~RotatingFile() {
        std::lock_guard<std::mutex> lock(mutex_);
        close_locked();
    }

    // Opens the live file in append mode. Returns false when it cannot, so a caller that
    // wants to refuse to start without an audit trail can.
    bool open() {
        std::lock_guard<std::mutex> lock(mutex_);
        close_locked();
        file_ = std::fopen(path_.c_str(), "ab");
        if (file_ == nullptr) {
            return false;
        }
        written_ = file_size_locked();
        return true;
    }

    bool is_open() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return file_ != nullptr;
    }

    // Appends one record. Returns the sequence it was written under; a record that could
    // not be written still consumes its sequence, so the gap in the file names itself.
    std::uint64_t append(const Record& record) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint64_t sequence = next_sequence_++;
        if (file_ == nullptr) {
            ++dropped_;
            return sequence;
        }
        std::string line = to_json(sequence, record);
        line.push_back('\n');
        if (written_ + line.size() > max_bytes_ && written_ > 0) {
            rotate_locked();
        }
        if (file_ == nullptr) {
            ++dropped_;
            return sequence;
        }
        if (std::fwrite(line.data(), 1, line.size(), file_) != line.size()) {
            ++dropped_;
            return sequence;
        }
        std::fflush(file_);
        written_ += line.size();
        return sequence;
    }

    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    const std::string& path() const noexcept { return path_; }

private:
    std::size_t file_size_locked() const {
        if (file_ == nullptr) {
            return 0;
        }
        const long position = std::ftell(file_);
        return position > 0 ? static_cast<std::size_t>(position) : 0;
    }

    std::string numbered(std::uint32_t index) const { return path_ + "." + std::to_string(index); }

    void close_locked() {
        if (file_ != nullptr) {
            std::fclose(file_);
            file_ = nullptr;
        }
        written_ = 0;
    }

    // The live file becomes .1, .1 becomes .2, and the oldest is removed. Renames rather
    // than copies, and the file is reopened rather than kept, so a rotation leaves no
    // handle on a name that now belongs to history.
    void rotate_locked() {
        close_locked();
        if (max_files_ == 1) {
            std::remove(path_.c_str());
        } else {
            std::remove(numbered(max_files_ - 1).c_str());
            for (std::uint32_t index = max_files_ - 1; index > 1; --index) {
                std::rename(numbered(index - 1).c_str(), numbered(index).c_str());
            }
            std::rename(path_.c_str(), numbered(1).c_str());
        }
        file_ = std::fopen(path_.c_str(), "ab");
        written_ = 0;
    }

    mutable std::mutex mutex_;
    std::string path_;
    std::size_t max_bytes_;
    std::uint32_t max_files_;
    std::FILE* file_ = nullptr;
    std::size_t written_ = 0;
    std::uint64_t next_sequence_ = 1;
    std::uint64_t dropped_ = 0;
};

// Sends every record to several sinks in order. Wired in front of a ring and a file so
// that "recent" and "durable" do not become an either-or decision for the application;
// the sinks are called on the caller's thread, so each one keeps its own lock and none
// blocks for longer than a write.
inline Sink fan_out(std::vector<Sink> sinks) {
    return [sinks = std::move(sinks)](const Record& record) {
        for (const Sink& sink : sinks) {
            if (sink) {
                sink(record);
            }
        }
    };
}

}  // namespace tinyrpc::audit

#endif  // TINYRPC_AUDIT_AUDIT_LOG_HPP
