// The durable audit sink: a caller never waits on the disk, the queue is bounded, and what a
// crash can cost is decided by a policy the caller chose rather than by luck.
#include "tinyrpc/audit/audit_log.hpp"

#include <gtest/gtest.h>

#include <chrono>  // IWYU pragma: keep
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::audit::AsyncFileSink;
using tinyrpc::audit::Durability;
using tinyrpc::audit::Record;

Record record_of(std::string_view method, ErrorCode outcome = ErrorCode::OK) {
    Record record;
    record.service = "admin";
    record.method = std::string(method);
    record.caller = "writer";
    record.role = "operator";
    record.peer = "127.0.0.1";
    record.outcome = outcome;
    return record;
}

std::string read_file(const std::string& path) {
    std::string text;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return text;
    }
    char chunk[512];
    std::size_t read = 0;
    while ((read = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
        text.append(chunk, read);
    }
    std::fclose(file);
    return text;
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

void remove_file(const std::string& path) {
    std::remove(path.c_str());
}

// The sequence a formatted line was written under, so a test can say "these two files are in
// order" without parsing the rest of the record.
std::uint64_t sequence_of(const std::string& line) {
    const std::string prefix = "\"seq\":";
    const std::size_t start = line.find(prefix);
    if (start == std::string::npos) {
        return 0;
    }
    return std::strtoull(line.c_str() + start + prefix.size(), nullptr, 10);
}

constexpr auto kPatience = std::chrono::milliseconds(5000);

// The ordinary case: what a caller submitted is in the file, in order, numbered from one, with
// the fields the record carried rather than a re-derived summary of them.
TEST(AsyncFileSinkTest, WritesWhatItAcceptedInOrder) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_audit.log";
    remove_file(path);
    AsyncFileSink sink(path);
    ASSERT_TRUE(sink.open());
    for (int index = 0; index < 3; ++index) {
        ASSERT_TRUE(sink.write(record_of("M" + std::to_string(index))));
    }
    ASSERT_TRUE(sink.flush(kPatience));

    const auto lines = lines_of(read_file(path));
    ASSERT_EQ(lines.size(), 3U);
    EXPECT_NE(lines[0].find("\"seq\":1"), std::string::npos) << lines[0];
    EXPECT_NE(lines[2].find("\"method\":\"M2\""), std::string::npos) << lines[2];
    EXPECT_NE(lines[0].find("\"role\":\"operator\""), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("\"peer\":\"127.0.0.1\""), std::string::npos) << lines[0];
    EXPECT_EQ(sink.written(), 3U);
    EXPECT_EQ(sink.dropped(), 0U);
    sink.close();
    remove_file(path);
}

// Closing drains: the shutdown path is allowed to be the last chance for a line, so nothing
// accepted before close may be missing from the file afterwards.
TEST(AsyncFileSinkTest, CloseDrainsWhatWasAlreadyAccepted) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_drain.log";
    remove_file(path);
    {
        AsyncFileSink sink(path);
        ASSERT_TRUE(sink.open());
        for (int index = 0; index < 20; ++index) {
            ASSERT_TRUE(sink.write(record_of("M" + std::to_string(index))));
        }
    }
    EXPECT_EQ(lines_of(read_file(path)).size(), 20U);
    remove_file(path);
}

// A sink that never opened has nowhere to put a record, and says so by counting it. The
// sequence is still spent, because a gap is how the file reports a loss to a reader.
TEST(AsyncFileSinkTest, ARecordAcceptedBeforeAnotherIsOpenIsCountedNotWritten) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_late.log";
    remove_file(path);
    AsyncFileSink sink(path);
    EXPECT_FALSE(sink.write(record_of("M0")));
    EXPECT_FALSE(sink.write(record_of("M1")));
    EXPECT_EQ(sink.dropped(), 2U);

    ASSERT_TRUE(sink.open());
    ASSERT_TRUE(sink.write(record_of("M2")));
    ASSERT_TRUE(sink.flush(kPatience));
    const auto lines = lines_of(read_file(path));
    ASSERT_EQ(lines.size(), 1U);
    // Not "seq":1: the two records lost before the file existed spent their numbers, and the
    // file that starts at three tells a reader that two are gone.
    EXPECT_NE(lines[0].find("\"seq\":3"), std::string::npos) << lines[0];
    sink.close();
    remove_file(path);
}

// The bound that keeps a flood from becoming a leak: a queue too small for what is submitted
// drops, counts, and never grows. Whatever happens, every accepted record is either written or
// counted -- the books balance, which is the property an operator relies on.
TEST(AsyncFileSinkTest, AFullQueueDropsAndTheBooksStillBalance) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_bound.log";
    remove_file(path);
    AsyncFileSink::Options options;
    options.queue_capacity = 4;
    options.batch_max = 2;
    AsyncFileSink sink(path, options);
    ASSERT_TRUE(sink.open());

    const int submitted = 400;
    for (int index = 0; index < submitted; ++index) {
        (void)sink.write(record_of("M" + std::to_string(index)));
    }
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_GT(sink.dropped(), 0U) << "a queue of four swallowed four hundred records";
    EXPECT_EQ(sink.submitted(), static_cast<std::uint64_t>(submitted));
    EXPECT_EQ(sink.written() + sink.dropped(), sink.submitted());
    EXPECT_EQ(lines_of(read_file(path)).size(), sink.written());
    sink.close();
    remove_file(path);
}

// Rotation is decided per batch, so no line is ever split across two files and the history
// reads on its own: newest file first, each one holding lines older than the one before it.
TEST(AsyncFileSinkTest, RotationKeepsWholeLinesInEveryFile) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_rotate.log";
    remove_file(path);
    remove_file(path + ".1");
    remove_file(path + ".2");
    AsyncFileSink::Options options;
    options.max_bytes = 400;
    options.max_files = 3;
    options.batch_max = 4;
    AsyncFileSink sink(path, options);
    ASSERT_TRUE(sink.open());
    for (int index = 0; index < 40; ++index) {
        ASSERT_TRUE(sink.write(record_of("M" + std::to_string(index))));
    }
    ASSERT_TRUE(sink.flush(kPatience));

    std::vector<std::vector<std::uint64_t>> per_file;
    for (const std::string& name : {path, path + ".1", path + ".2"}) {
        const std::string text = read_file(name);
        if (text.empty()) {
            continue;
        }
        EXPECT_EQ(text.back(), '\n') << name << " ends in half a line";
        std::vector<std::uint64_t> sequences;
        for (const std::string& line : lines_of(text)) {
            EXPECT_EQ(line.rfind("{\"seq\":", 0), 0U) << name << ": " << line;
            sequences.push_back(sequence_of(line));
        }
        per_file.push_back(std::move(sequences));
    }
    ASSERT_FALSE(per_file.empty());
    // The live file is the newest, and every older file's lines precede the newer file's.
    EXPECT_EQ(per_file.front().back(), 40U) << "the newest line is not in the live file";
    for (std::size_t index = 1; index < per_file.size(); ++index) {
        EXPECT_LT(per_file[index].back(), per_file[index - 1].front())
            << "a batch straddled a rotation";
    }
    sink.close();
    remove_file(path);
    remove_file(path + ".1");
    remove_file(path + ".2");
}

// The default policy: a record that is not OK is synced before the writer moves on, an OK one
// is not. That is the trade the issue asks for -- the lines an operator reads after an incident
// are the non-OK ones -- and it is observable as a sync count rather than as a claim.
TEST(AsyncFileSinkTest, TheDefaultSyncsRefusalsAndNotRoutineSuccess) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_policy.log";
    remove_file(path);
    AsyncFileSink sink(path);
    ASSERT_TRUE(sink.open());
    ASSERT_TRUE(sink.write(record_of("One", ErrorCode::OK)));
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_EQ(sink.syncs(), 0U) << "a successful change paid for a sync it did not need";

    ASSERT_TRUE(sink.write(record_of("Two", ErrorCode::PERMISSION_DENIED)));
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_EQ(sink.syncs(), 1U) << "a denial was left in the page cache";
    sink.close();
    remove_file(path);
}

// `OnRotation` is the cheap bound: no sync until the file turns over, and then one so the
// history is safe before it becomes history.
TEST(AsyncFileSinkTest, SyncOnRotationWaitsForTheRotation) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_onrotation.log";
    remove_file(path);
    remove_file(path + ".1");
    AsyncFileSink::Options options;
    options.max_bytes = 400;
    options.max_files = 2;
    options.batch_max = 4;
    options.durability = Durability::OnRotation;
    AsyncFileSink sink(path, options);
    ASSERT_TRUE(sink.open());
    for (int index = 0; index < 40; ++index) {
        ASSERT_TRUE(sink.write(record_of("M" + std::to_string(index))));
    }
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_GE(sink.syncs(), 1U) << "the file rotated without a sync to mark it";
    sink.close();
    remove_file(path);
    remove_file(path + ".1");
}

// `EveryRecord` is the expensive promise, and it has to be distinguishable from the cheap ones
// or the knob is decoration.
TEST(AsyncFileSinkTest, SyncEveryRecordPaysPerLine) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_every.log";
    remove_file(path);
    AsyncFileSink::Options options;
    options.durability = Durability::EveryRecord;
    AsyncFileSink sink(path, options);
    ASSERT_TRUE(sink.open());
    for (int index = 0; index < 5; ++index) {
        ASSERT_TRUE(sink.write(record_of("M" + std::to_string(index))));
    }
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_EQ(sink.syncs(), 5U);
    sink.close();
    remove_file(path);
}

// The sink is a sink: it plugs in beside the ring through the same seam the admin plane already
// exposes, so wiring a durable copy needs no new dependency in the plane.
TEST(AsyncFileSinkTest, PlugsInAsASinkBesideTheRing) {
    const std::string path = ::testing::TempDir() + "tinyrpc_async_fanout.log";
    remove_file(path);
    tinyrpc::audit::RingLog ring(8);
    AsyncFileSink sink(path);
    ASSERT_TRUE(sink.open());
    const tinyrpc::audit::Sink fan =
        tinyrpc::audit::fan_out({[&ring](const Record& record) { ring.append(record); },
                                 [&sink](const Record& record) { sink(record); }});
    fan(record_of("One"));
    ASSERT_TRUE(sink.flush(kPatience));
    EXPECT_EQ(ring.size(), 1U);
    EXPECT_EQ(lines_of(read_file(path)).size(), 1U);
    sink.close();
    remove_file(path);
}

}  // namespace
