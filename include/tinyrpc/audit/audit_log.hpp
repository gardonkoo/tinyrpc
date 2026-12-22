#ifndef TINYRPC_AUDIT_AUDIT_LOG_HPP
#define TINYRPC_AUDIT_AUDIT_LOG_HPP

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <io.h>
#else
#include <unistd.h>
#endif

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
        write_locked(to_line(sequence, record));
        return sequence;
    }

    // One already formatted line, numbered by the caller. A sink that queues has to number a
    // record when it accepts it rather than when it writes it, otherwise a record dropped in
    // the queue would leave no gap and the file would read as if nothing were missing.
    bool write_line(std::string_view line) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_ == nullptr) {
            ++dropped_;
            return false;
        }
        return write_locked(line);
    }

    // Several formatted lines in one write. Rotation is decided before the block, so a batch
    // is never split across two files: half a line at the end of `.1` would make the history
    // unreadable by anything that reads it back line by line.
    bool write_block(std::string_view block) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_ == nullptr) {
            ++dropped_;
            return false;
        }
        return write_locked(block);
    }

    // Pushes what has been written out of the process buffer. Cheap, and what "the file has
    // the line" means today.
    bool flush() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_ == nullptr) {
            return false;
        }
        return std::fflush(file_) == 0;
    }

    // Flushes and then syncs, which is what survives the machine rather than the process.
    // A caller chooses when to pay it; the audit trail is worth the syscall at the points
    // where it matters, not on every line at the points where it does not.
    bool durable() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_ == nullptr) {
            return false;
        }
        if (std::fflush(file_) != 0) {
            return false;
        }
        return sync_locked();
    }

    // How many times the live file has been rotated. A sink that syncs on rotation has to be
    // able to notice one happened.
    std::uint32_t rotations() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rotations_;
    }

    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    const std::string& path() const noexcept { return path_; }

private:
    static std::string to_line(std::uint64_t sequence, const Record& record) {
        std::string line = to_json(sequence, record);
        line.push_back('\n');
        return line;
    }

    // Rotation, the write, and the flush, all under the lock the callers already hold. The
    // block is written as one piece: `fwrite` of a single buffer is one call to the kernel
    // instead of one per record, which is the cost the queue exists to amortise.
    bool write_locked(std::string_view block) {
        if (file_ == nullptr) {
            return false;
        }
        if (written_ + block.size() > max_bytes_ && written_ > 0) {
            rotate_locked();
        }
        if (file_ == nullptr) {
            return false;
        }
        if (std::fwrite(block.data(), 1, block.size(), file_) != block.size()) {
            ++dropped_;
            return false;
        }
        std::fflush(file_);
        written_ += block.size();
        return true;
    }

#if defined(_WIN32) && !defined(__CYGWIN__)
    bool sync_locked() { return ::_commit(::_fileno(file_)) == 0; }
#else
    bool sync_locked() { return ::fsync(::fileno(file_)) == 0; }
#endif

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
        ++rotations_;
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
    std::uint32_t rotations_ = 0;
};

// When the bytes a sink has accepted are made to survive the machine rather than the process.
// `fflush` hands a line to the kernel; only `fsync` survives the box losing power, and only
// the caller knows which records are worth that syscall.
enum class Durability {
    // Sync every record. The strongest promise and the most expensive: one sync per line.
    EveryRecord,
    // Sync the records whose outcome is not OK -- a refusal, a denial, a failed change -- and
    // let the bulk of successful traffic ride the queue. This is the default because the lines
    // an operator reads after an incident are exactly the non-OK ones.
    SyncCritical,
    // Sync when the live file rotates, so an incident's window is bounded by the rotation size
    // rather than by the queue. Cheapest that still bounds loss by something other than luck.
    OnRotation,
    // Sync only on close. The weakest promise; correct when the file is on a filesystem that
    // already orders writes (a journaling fs with `commit=0` disabled) or when the shipping
    // pipeline elsewhere is the real durable copy.
    OnShutdown,
};

// A durable audit sink that a caller never waits on: records are queued and one thread writes
// them, a batch per write, so the thread that just refused a call pays a queue push instead of
// a `fwrite`.
//
// The queue is bounded. An audit sink must never be a way to exhaust memory -- the traffic that
// fills the queue is precisely the traffic an attacker chooses -- so a full queue is a counted
// drop, and the record still consumes its sequence number: the gap in the file is how a reader
// learns that something is missing, which is more honest than a file that reads as complete.
//
// What a caller gives up is bounded loss on a crash: up to one batch plus whatever the writer
// had not synced. `Durability` is where that trade is made explicit, and the default syncs the
// refusals and denials -- the lines that matter afterwards -- before the writer moves on.
//
// The class is a sink by shape (`operator()`), so it wires in beside `RingLog` through
// `fan_out` or `AdminServer::set_audit_sink` without the admin plane learning about threads.
class AsyncFileSink {
public:
    struct Options {
        std::size_t max_bytes = AUDIT_FILE_MAX_BYTES;
        std::uint32_t max_files = AUDIT_FILE_MAX_FILES;
        std::size_t queue_capacity = AUDIT_ASYNC_QUEUE_CAPACITY;
        std::size_t batch_max = AUDIT_ASYNC_BATCH_MAX;
        Durability durability = Durability::SyncCritical;
    };

    explicit AsyncFileSink(std::string path) : AsyncFileSink(std::move(path), Options{}) {}

    AsyncFileSink(std::string path, Options options)
        : file_(std::move(path), options.max_bytes, options.max_files),
          options_(options),
          batch_max_(options.batch_max == 0 ? 1 : options.batch_max),
          queue_capacity_(options.queue_capacity == 0 ? 1 : options.queue_capacity) {}

    // Draining on the way out is the whole "flush on shutdown" promise: the writer is asked to
    // stop only after the queue is empty, and the last bytes are synced after it has stopped.
    ~AsyncFileSink() { close(); }

    AsyncFileSink(const AsyncFileSink&) = delete;
    AsyncFileSink& operator=(const AsyncFileSink&) = delete;

    // Opens the live file and starts the writer. Until this succeeds everything submitted is
    // counted as dropped, because a sink with nowhere to write has nothing better to say.
    bool open() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (opened_) {
            return true;
        }
        if (!file_.open()) {
            return false;
        }
        opened_ = true;
        stopping_ = false;
        writer_ = std::thread([this] { run(); });
        return true;
    }

    // Stops the writer after it has drained what was already accepted, syncs, and leaves the
    // sink closed. Idempotent: the destructor and an explicit call can both ask.
    void close() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!opened_) {
                return;
            }
            stopping_ = true;
        }
        wake_.notify_all();
        if (writer_.joinable()) {
            writer_.join();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            opened_ = false;
            stopping_ = false;
        }
        file_.durable();
    }

    bool is_open() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return opened_;
    }

    // Accepts one record. Returns false when it was dropped -- queue full, or the sink is not
    // open. A caller is free to ignore the answer: losing an audit line must not change what a
    // request is answered, which is why this is not an error.
    bool write(const Record& record) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++submitted_;
            const std::uint64_t sequence = next_sequence_++;
            if (!opened_ || queue_.size() >= queue_capacity_) {
                ++dropped_;
                return false;
            }
            queue_.push_back(Entry{sequence, record});
        }
        wake_.notify_one();
        return true;
    }

    void operator()(const Record& record) { (void)write(record); }

    // Waits until everything accepted before the call has been written and flushed. Returns
    // false on timeout, which is the answer a shutdown path needs in order to decide whether to
    // report a loss rather than hang on it.
    bool flush(std::chrono::milliseconds timeout) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            const bool drained =
                idle_.wait_for(lock, timeout, [this] { return queue_.empty() && !writing_; });
            if (!drained) {
                return false;
            }
        }
        return file_.flush();
    }

    // What has been accepted, what has reached the file, and what was lost on the way. The
    // three add up, which is the only property a reader of these counters actually needs.
    std::uint64_t submitted() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return submitted_;
    }

    std::uint64_t written() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return written_;
    }

    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    // How many times the writer paid for a sync. Exposed because "the refusals are synced" is a
    // claim a test can check without strace.
    std::uint64_t syncs() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return syncs_;
    }

    const std::string& path() const noexcept { return file_.path(); }

private:
    struct Entry {
        std::uint64_t sequence = 0;
        Record record;
    };

    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) {
                    return;
                }
                continue;
            }
            std::vector<Entry> batch;
            batch.reserve(std::min(batch_max_, queue_.size()));
            while (!queue_.empty() && batch.size() < batch_max_) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
            writing_ = true;
            lock.unlock();

            bool written = true;
            std::uint64_t sync_count = 0;
            if (options_.durability == Durability::EveryRecord) {
                for (const Entry& entry : batch) {
                    std::string line = to_json(entry.sequence, entry.record);
                    line.push_back('\n');
                    written = file_.write_line(line) && written;
                    if (written && file_.durable()) {
                        ++sync_count;
                    }
                }
            } else {
                bool critical = false;
                std::string block;
                for (const Entry& entry : batch) {
                    if (entry.record.outcome != ErrorCode::OK) {
                        critical = true;
                    }
                    block += to_json(entry.sequence, entry.record);
                    block.push_back('\n');
                }
                const std::uint32_t before = file_.rotations();
                written = file_.write_block(block);
                if (written) {
                    const bool sync_now =
                        (critical && options_.durability == Durability::SyncCritical) ||
                        (options_.durability == Durability::OnRotation &&
                         file_.rotations() != before);
                    if (sync_now && file_.durable()) {
                        ++sync_count;
                    }
                }
            }

            lock.lock();
            if (written) {
                written_ += batch.size();
            } else {
                dropped_ += batch.size();
            }
            syncs_ += sync_count;
            writing_ = false;
            idle_.notify_all();
        }
    }

    RotatingFile file_;
    Options options_;
    std::size_t batch_max_;
    std::size_t queue_capacity_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::deque<Entry> queue_;
    std::thread writer_;
    bool opened_ = false;
    bool writing_ = false;
    bool stopping_ = false;
    std::uint64_t next_sequence_ = 1;
    std::uint64_t submitted_ = 0;
    std::uint64_t written_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t syncs_ = 0;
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
