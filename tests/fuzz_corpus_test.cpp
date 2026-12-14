#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// The frame corpus is generated, and generated files rot: a seed written before a frame
// gained a rule keeps coming out of the generator, the fuzzer inherits it as a valid
// starting point, and nothing notices. This test is what notices. Every file the
// generator writes into the accepted directory has to decode, and every file it writes
// into the refused one has to be turned down; the bytes themselves come from
// fuzz/corpus/generate_frame_seeds.py, which is the record of how they were built.
//
// The corpus is generated at build time rather than checked in: a seed is a binary file,
// and a binary file in a diff cannot be reviewed, while the script that produces it can.
namespace fuzz_corpus_test {

namespace fs = std::filesystem;

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::RPC_FRAME_HEADER_SIZE;
using tinyrpc::codec::decode_frame;
using tinyrpc::codec::encode_frame;
using tinyrpc::codec::Frame;

std::vector<std::uint8_t> read_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file),
                                     std::istreambuf_iterator<char>());
}

std::vector<fs::path> seeds_in(const char* directory) {
    const fs::path root = fs::path(TINYRPC_FUZZ_CORPUS_DIR) / directory;
    std::vector<fs::path> files;
    if (!fs::is_directory(root)) {
        ADD_FAILURE() << "missing generated corpus directory: " << root.string()
                      << " (the tinyrpc_fuzz_corpus target writes it)";
        return files;
    }
    for (const fs::directory_entry& entry : fs::directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".bin") {
            files.push_back(entry.path());
        }
    }
    return files;
}

// Re-encodes a decoded frame and decodes that again: the pair has to survive both
// directions, which is the property an external peer depends on when it answers a seed
// the same way this build would.
void expect_round_trip(const Frame& frame, const char* name) {
    Buffer encoded;
    ASSERT_TRUE(encode_frame(frame.header, frame.metadata, frame.service_name, frame.method_name,
                             frame.payload, encoded)
                    .has_value())
        << name;
    ASSERT_GE(encoded.size(), RPC_FRAME_HEADER_SIZE) << name;

    const auto again = decode_frame(encoded.view());
    ASSERT_TRUE(again.has_value()) << name;
    const Frame& copy = again.value();

    EXPECT_EQ(copy.header.type, frame.header.type) << name;
    EXPECT_EQ(copy.header.flags, frame.header.flags) << name;
    EXPECT_EQ(copy.header.status, frame.header.status) << name;
    EXPECT_EQ(copy.header.request_id, frame.header.request_id) << name;
    EXPECT_EQ(copy.service_name.as_string_view(), frame.service_name.as_string_view()) << name;
    EXPECT_EQ(copy.method_name.as_string_view(), frame.method_name.as_string_view()) << name;
    EXPECT_EQ(copy.payload.as_string_view(), frame.payload.as_string_view()) << name;

    EXPECT_EQ(copy.metadata.deadline_unix_ms, frame.metadata.deadline_unix_ms) << name;
    EXPECT_EQ(copy.metadata.span_id, frame.metadata.span_id) << name;
    EXPECT_EQ(copy.metadata.trace_id, frame.metadata.trace_id) << name;
    EXPECT_EQ(copy.metadata.idempotency_key, frame.metadata.idempotency_key) << name;
}

TEST(FuzzCorpusTest, HoldsEveryAcceptedFrameShape) {
    const std::vector<fs::path> files = seeds_in("frame");
    // The count is part of the contract: a generator that lost a shape silently would
    // still pass "every file decodes" and stop covering the newer types.
    EXPECT_GE(files.size(), 13U);
}

TEST(FuzzCorpusTest, DecodesEveryAcceptedSeed) {
    for (const fs::path& path : seeds_in("frame")) {
        const std::vector<std::uint8_t> bytes = read_file(path);
        ASSERT_FALSE(bytes.empty()) << path.string();
        const BufferView view(bytes.data(), bytes.size());
        const auto decoded = decode_frame(view);
        EXPECT_TRUE(decoded.has_value()) << path.string();
        if (decoded.has_value()) {
            expect_round_trip(decoded.value(), path.string().c_str());
        }
    }
}

TEST(FuzzCorpusTest, RefusesEveryRejectedSeed) {
    for (const fs::path& path : seeds_in("frame-invalid")) {
        const std::vector<std::uint8_t> bytes = read_file(path);
        ASSERT_FALSE(bytes.empty()) << path.string();
        const BufferView view(bytes.data(), bytes.size());
        EXPECT_FALSE(decode_frame(view).has_value()) << path.string();
    }
}

}  // namespace fuzz_corpus_test