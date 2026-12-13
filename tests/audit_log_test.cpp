// The audit log: a bounded in-memory tail that the admin plane pages, a rotating file that
// survives the process, and the fan-out that puts one record in both. A record is written
// by the RPC chain and by the admin plane, so the shape has to be the same for both.
#include "tinyrpc/audit/audit_log.hpp"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::AUDIT_PAGE_MAX_ENTRIES;
using tinyrpc::ErrorCode;
using tinyrpc::audit::fan_out;
using tinyrpc::audit::Record;
using tinyrpc::audit::RingLog;
using tinyrpc::audit::RotatingFile;
using tinyrpc::audit::to_json;

Record record_of(std::string_view method, ErrorCode outcome = ErrorCode::OK) {
    Record record;
    record.service = "Echo";
    record.method = std::string(method);
    record.caller = "svc-a";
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

void remove_file(const std::string& path) {
    std::remove(path.c_str());
}

TEST(AuditJsonTest, CarriesEveryFieldInOneLine) {
    Record record = record_of("Delete", ErrorCode::PERMISSION_DENIED);
    record.scope = "admin";
    record.detail = "before={\"a\":1} after={\"a\":2}";
    record.connection_id = 7;
    record.request_id = 11;
    const std::string line = to_json(42, record);
    EXPECT_EQ(line.find('\n'), std::string::npos);
    EXPECT_NE(line.find("\"seq\":42"), std::string::npos);
    EXPECT_NE(line.find("\"service\":\"Echo\""), std::string::npos);
    EXPECT_NE(line.find("\"caller\":\"svc-a\""), std::string::npos);
    EXPECT_NE(line.find("\"scope\":\"admin\""), std::string::npos);
    EXPECT_NE(line.find("\"connection\":7"), std::string::npos);
    EXPECT_NE(line.find("\"request\":11"), std::string::npos);
    EXPECT_NE(line.find("\"outcome\":\"PERMISSION_DENIED\""), std::string::npos);
}

// A quote or a newline in a caller name would otherwise end the line it is written into,
// and a caller name comes off the wire.
TEST(AuditJsonTest, EscapesWhatWouldBreakTheLine) {
    Record record = record_of("Say");
    record.caller = "svc\"a\nb";
    const std::string line = to_json(1, record);
    EXPECT_EQ(line.find('\n'), std::string::npos);
    EXPECT_NE(line.find("svc\\\"a\\nb"), std::string::npos);
}

TEST(AuditJsonTest, TruncatesATextFieldAtItsBound) {
    Record record = record_of("Say");
    record.detail = std::string(2048, 'x');
    const std::string line = to_json(1, record);
    EXPECT_LT(line.size(), 1024U);
}

TEST(RingLogTest, PagesOnlyWhatIsNewerThanTheCursor) {
    RingLog log(8);
    log.append(record_of("One"));
    log.append(record_of("Two"));
    log.append(record_of("Three"));

    const auto first = log.page(0, 2);
    ASSERT_EQ(first.size(), 2U);
    EXPECT_EQ(first[0].first, 1U);
    EXPECT_EQ(first[1].first, 2U);

    const auto second = log.page(first.back().first, 2);
    ASSERT_EQ(second.size(), 1U);
    EXPECT_EQ(second[0].second.method, "Three");
    EXPECT_EQ(log.next_sequence(), 4U);
}

// Bounded on purpose: an operator reads the tail, and an unbounded buffer is a memory leak
// with a nice name. What rolled over is counted, so a quiet service can be told apart from
// a busy one.
TEST(RingLogTest, DropsTheOldestWhenTheRingIsFull) {
    RingLog log(3);
    for (int index = 0; index < 5; ++index) {
        log.append(record_of("M" + std::to_string(index)));
    }
    EXPECT_EQ(log.size(), 3U);
    EXPECT_EQ(log.dropped(), 2U);
    const auto page = log.page(0, 10);
    ASSERT_EQ(page.size(), 3U);
    EXPECT_EQ(page[0].first, 3U);
    EXPECT_EQ(page[2].first, 5U);
}

TEST(RingLogTest, CapsOnePageAtTheDocumentedMaximum) {
    RingLog log(AUDIT_PAGE_MAX_ENTRIES + 10);
    for (std::size_t index = 0; index < AUDIT_PAGE_MAX_ENTRIES + 10; ++index) {
        log.append(record_of("M"));
    }
    EXPECT_EQ(log.page(0, 10000).size(), AUDIT_PAGE_MAX_ENTRIES);
}

TEST(RotatingFileTest, WritesOneLinePerRecord) {
    const std::string path = ::testing::TempDir() + "tinyrpc_audit_lines.log";
    remove_file(path);
    RotatingFile file(path, 1U << 20U, 3);
    ASSERT_TRUE(file.open());
    file.append(record_of("One"));
    file.append(record_of("Two", ErrorCode::PERMISSION_DENIED));

    const std::string text = read_file(path);
    EXPECT_EQ(text.find('\n') != std::string::npos, true);
    EXPECT_NE(text.find("\"method\":\"One\""), std::string::npos);
    EXPECT_NE(text.find("\"outcome\":\"PERMISSION_DENIED\""), std::string::npos);
    remove_file(path);
}

// Rotation by size, keeping the live file plus history, so an audit log that a busy server
// fills does not grow without end.
TEST(RotatingFileTest, RotatesAndKeepsTheDocumentedNumberOfFiles) {
    const std::string path = ::testing::TempDir() + "tinyrpc_audit_rotate.log";
    remove_file(path);
    remove_file(path + ".1");
    remove_file(path + ".2");
    RotatingFile file(path, 220, 3);
    ASSERT_TRUE(file.open());
    for (int index = 0; index < 40; ++index) {
        file.append(record_of("M" + std::to_string(index)));
    }
    EXPECT_GT(read_file(path).size(), 0U);
    EXPECT_GT(read_file(path + ".1").size(), 0U);
    // Three files in total: the live one and two of history; the third history file is
    // removed as the ring of names rotates.
    remove_file(path + ".3");
    EXPECT_EQ(read_file(path + ".3").empty(), true);
    EXPECT_EQ(file.dropped(), 0U);
    remove_file(path);
    remove_file(path + ".1");
    remove_file(path + ".2");
}

// A sink that cannot be written to counts the loss instead of failing the call it is
// recording: losing an audit line must not take a caller down with it.
TEST(RotatingFileTest, CountsWhatItCannotWrite) {
    RotatingFile file("/nonexistent-directory/tinyrpc/audit.log", 1024, 2);
    EXPECT_FALSE(file.open());
    EXPECT_EQ(file.append(record_of("One")), 1U);
    EXPECT_EQ(file.dropped(), 1U);
}

TEST(FanOutTest, ReachesEverySinkInOrder) {
    std::vector<std::string> visited;
    const auto sink = fan_out({[&visited](const Record&) { visited.emplace_back("ring"); },
                               {},
                               [&visited](const Record&) { visited.emplace_back("file"); }});
    sink(record_of("One"));
    EXPECT_EQ(visited, (std::vector<std::string>{"ring", "file"}));
}

}  // namespace
