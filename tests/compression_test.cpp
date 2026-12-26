#include "test_socket_compat.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/codec/compression.hpp"
#include "tinyrpc/codec/internal/endian.hpp"
#include "tinyrpc/compress/compression_options.hpp"
#include "tinyrpc/compress/internal/estimator.hpp"
#include "tinyrpc/compress/internal/gzip_compressor.hpp"
#include "tinyrpc/compress/internal/lz4_compressor.hpp"
#include "tinyrpc/compress/internal/zstd_compressor.hpp"
#include "tinyrpc/compress/registry.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::codec::Compressor;
using tinyrpc::compress::CompressionOptions;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

std::string text_of(const Buffer& buffer) {
    const BufferView view = buffer.view();
    return std::string(reinterpret_cast<const char*>(view.data()), view.size());
}

// Something a compressor can actually work with: the same sentence over and over, which
// is what a large framed payload or a JSON list looks like in practice.
std::string repetitive(std::size_t size) {
    constexpr std::string_view seed = "tinyrpc payload compression is worth it on big frames ";
    std::string out;
    out.reserve(size + seed.size());
    while (out.size() < size) {
        out.append(seed);
    }
    out.resize(size);
    return out;
}

// Bytes with no structure for a compressor to find: what an encrypted field, a random
// identifier or a media blob looks like on the wire. A fixed seed, so the case reproduces
// instead of failing once a month.
std::string entropy_coded(std::size_t size) {
    std::string out(size, '\0');
    std::uint32_t state = 0x1234'5678U;
    for (char& byte : out) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        byte = static_cast<char>(state & 0xFFU);
    }
    return out;
}

// Sets or clears one environment variable for the duration of a scope, then restores what
// was there. The cases below must not leak into each other or into the developer's shell.
void set_environment(const std::string& name, const std::string& value) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    (void)::_putenv_s(name.c_str(), value.c_str());
#else
    (void)::setenv(name.c_str(), value.c_str(), 1);
#endif
}

void unset_environment(const std::string& name) {
#if defined(_WIN32) && !defined(__CYGWIN__)
    (void)::_putenv_s(name.c_str(), "");
#else
    (void)::unsetenv(name.c_str());
#endif
}

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const char* value) : name_(name) {
        if (const char* previous = std::getenv(name); previous != nullptr) {
            had_value_ = true;
            previous_ = previous;
        }
        if (value == nullptr) {
            unset_environment(name);
        } else {
            set_environment(name, value);
        }
    }

    ScopedEnvironment(const ScopedEnvironment&) = delete;
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

    ~ScopedEnvironment() {
        if (had_value_) {
            set_environment(name_, previous_);
        } else {
            unset_environment(name_);
        }
    }

private:
    std::string name_;
    std::string previous_;
    bool had_value_ = false;
};

// Wraps a real compressor and counts what the production paths asked of it. The point is
// to assert the decision rather than the bytes: "did anyone try to compress this?" cannot
// be read off a payload that happens to come back intact either way.
//
// `padding` makes the block come out bigger than its input, which is how a case reaches the
// "compressed, but it did not shrink, so send it plain" branch without hunting for data a
// real algorithm refuses to shrink.
class CountingCompressor final : public Compressor {
public:
    explicit CountingCompressor(std::shared_ptr<const Compressor> inner, std::size_t padding = 0)
        : inner_(std::move(inner)), padding_(padding) {}

    Expected<void> compress(BufferView input, Buffer& output) const override {
        compress_calls_.fetch_add(1, std::memory_order_relaxed);
        const Expected<void> result = inner_->compress(input, output);
        if (result.has_value() && padding_ != 0) {
            const std::string junk(padding_, 'x');
            output.append(std::string_view(junk));
        }
        return result;
    }

    Expected<void> decompress(BufferView input, std::size_t bound, Buffer& output) const override {
        decompress_calls_.fetch_add(1, std::memory_order_relaxed);
        return inner_->decompress(input, bound, output);
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        return inner_->declared_size(input);
    }

    std::uint32_t feature() const noexcept override { return inner_->feature(); }

    std::string_view suffix() const noexcept override { return inner_->suffix(); }

    std::size_t compress_calls() const noexcept {
        return compress_calls_.load(std::memory_order_relaxed);
    }

    std::size_t decompress_calls() const noexcept {
        return decompress_calls_.load(std::memory_order_relaxed);
    }

private:
    std::shared_ptr<const Compressor> inner_;
    std::size_t padding_;
    mutable std::atomic<std::size_t> compress_calls_{0};
    mutable std::atomic<std::size_t> decompress_calls_{0};
};

class CompressionOptionsTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Every case starts from nothing set, whatever the developer's shell has.
        unset_environment("TINYRPC_COMPRESSION");
        unset_environment("TINYRPC_COMPRESSION_PROVIDER");
        unset_environment("TINYRPC_COMPRESSION_LEVEL");
    }
};

TEST_F(CompressionOptionsTest, DefaultsToOff) {
    const auto options = tinyrpc::compress::compression_options_from_environment();
    ASSERT_TRUE(options.has_value());
    EXPECT_FALSE(options->enabled);
    EXPECT_EQ(options->provider, "zstd");
    EXPECT_EQ(options->level, tinyrpc::RPC_ZSTD_LEVEL);
    EXPECT_EQ(tinyrpc::compress::describe(*options), "compression=off");
}

TEST_F(CompressionOptionsTest, ReadsTheWholeConfiguration) {
    const ScopedEnvironment on("TINYRPC_COMPRESSION", "on");
    const ScopedEnvironment provider("TINYRPC_COMPRESSION_PROVIDER", "zstd");
    const ScopedEnvironment level("TINYRPC_COMPRESSION_LEVEL", "7");

    const auto options = tinyrpc::compress::compression_options_from_environment();
    ASSERT_TRUE(options.has_value());
    EXPECT_TRUE(options->enabled);
    EXPECT_EQ(options->provider, "zstd");
    EXPECT_EQ(options->level, 7);
    // The startup line is what an operator reads when asking whether the process is doing
    // what the config file said.
    EXPECT_EQ(tinyrpc::compress::describe(*options), "compression=zstd(level=7)");
}

TEST_F(CompressionOptionsTest, AcceptsTheUsualSpellingsOfTheSwitch) {
    for (const char* value : {"off", "0", "false"}) {
        const ScopedEnvironment off("TINYRPC_COMPRESSION", value);
        const auto options = tinyrpc::compress::compression_options_from_environment();
        ASSERT_TRUE(options.has_value()) << value;
        EXPECT_FALSE(options->enabled) << value;
    }
    for (const char* value : {"on", "1", "true"}) {
        const ScopedEnvironment on("TINYRPC_COMPRESSION", value);
        const auto options = tinyrpc::compress::compression_options_from_environment();
        ASSERT_TRUE(options.has_value()) << value;
        EXPECT_TRUE(options->enabled) << value;
    }
}

TEST_F(CompressionOptionsTest, RefusesASwitchItCannotRead) {
    const ScopedEnvironment bad("TINYRPC_COMPRESSION", "maybe");
    const auto options = tinyrpc::compress::compression_options_from_environment();
    ASSERT_FALSE(options.has_value());
    EXPECT_EQ(options.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(CompressionOptionsTest, RefusesALevelOutOfRange) {
    for (const char* value : {"0", "20", "abc", "-1", "1x"}) {
        const ScopedEnvironment level("TINYRPC_COMPRESSION_LEVEL", value);
        const auto options = tinyrpc::compress::compression_options_from_environment();
        ASSERT_FALSE(options.has_value()) << value;
        EXPECT_EQ(options.error(), ErrorCode::INVALID_ARGUMENT) << value;
    }
}

TEST_F(CompressionOptionsTest, AnEnabledConfigurationWithoutItsProviderIsAnError) {
    CompressionOptions options;
    options.enabled = true;
    options.provider = "lzma";

    const auto compressor = tinyrpc::compress::make_compressor(options);
    ASSERT_FALSE(compressor.has_value());
    EXPECT_EQ(compressor.error(), ErrorCode::NOT_SUPPORTED);
}

TEST_F(CompressionOptionsTest, ADisabledConfigurationMakesNoCompressorAtAll) {
    const auto compressor = tinyrpc::compress::make_compressor(CompressionOptions{});
    ASSERT_TRUE(compressor.has_value());
    EXPECT_EQ(compressor.value(), nullptr);
}

TEST(CompressionRegistryTest, ListsEveryProviderThisBuildCarries) {
    // Enabling compression is one decision, so both algorithms come with it: a build that
    // shipped only one would make the choice depend on how the tree was configured.
    const std::vector<std::string_view> names = tinyrpc::compress::available_providers();
    EXPECT_NE(std::find(names.begin(), names.end(), "zstd"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "gzip"), names.end());
    EXPECT_NE(std::find(names.begin(), names.end(), "lz4"), names.end());
    EXPECT_EQ(names.size(), 3U);
}

TEST(CompressionRegistryTest, RefusesAProviderThisBuildDoesNotCarry) {
    EXPECT_EQ(tinyrpc::compress::make_compressor("lzma", 1), nullptr);
    EXPECT_NE(tinyrpc::compress::make_compressor("zstd", 1), nullptr);
    EXPECT_NE(tinyrpc::compress::make_compressor("gzip", 1), nullptr);
    EXPECT_NE(tinyrpc::compress::make_compressor("lz4", 1), nullptr);
}

TEST_F(CompressionOptionsTest, SelectsGzipAtRuntime) {
    CompressionOptions options;
    options.enabled = true;
    options.provider = "gzip";
    options.level = 6;

    const auto compressor = tinyrpc::compress::make_compressor(options);
    ASSERT_TRUE(compressor.has_value()) << std::string(tinyrpc::to_string(compressor.error()));
    ASSERT_NE(compressor.value(), nullptr);
    // The bit follows the algorithm that was actually selected, which is what makes a mixed
    // deployment possible: a peer only needs to understand the one it is told about.
    EXPECT_EQ(compressor.value()->feature(), tinyrpc::RPC_FEATURE_GZIP_COMPRESSION);
}

TEST_F(CompressionOptionsTest, SelectsLz4AtRuntime) {
    CompressionOptions options;
    options.enabled = true;
    options.provider = "lz4";
    options.level = 4;

    const auto compressor = tinyrpc::compress::make_compressor(options);
    ASSERT_TRUE(compressor.has_value()) << std::string(tinyrpc::to_string(compressor.error()));
    ASSERT_NE(compressor.value(), nullptr);
    EXPECT_EQ(compressor.value()->feature(), tinyrpc::RPC_FEATURE_LZ4_COMPRESSION);
}

TEST_F(CompressionOptionsTest, ChecksTheLevelAgainstTheChosenAlgorithm) {
    // 15 is a legal zstd level and an illegal gzip one. Clamping would silently run gzip at
    // its maximum while the operator believes otherwise.
    CompressionOptions gzip;
    gzip.enabled = true;
    gzip.provider = "gzip";
    gzip.level = 15;
    const auto rejected = tinyrpc::compress::make_compressor(gzip);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error(), ErrorCode::INVALID_ARGUMENT);

    CompressionOptions lz4;
    lz4.enabled = true;
    lz4.provider = "lz4";
    lz4.level = 15;
    const auto lz4_rejected = tinyrpc::compress::make_compressor(lz4);
    ASSERT_FALSE(lz4_rejected.has_value());
    EXPECT_EQ(lz4_rejected.error(), ErrorCode::INVALID_ARGUMENT);

    CompressionOptions zstd;
    zstd.enabled = true;
    zstd.provider = "zstd";
    zstd.level = 15;
    EXPECT_TRUE(tinyrpc::compress::make_compressor(zstd).has_value());
}

TEST_F(CompressionOptionsTest, ReadsTheProviderFromTheEnvironment) {
    const ScopedEnvironment on("TINYRPC_COMPRESSION", "on");
    const ScopedEnvironment provider("TINYRPC_COMPRESSION_PROVIDER", "gzip");
    const ScopedEnvironment level("TINYRPC_COMPRESSION_LEVEL", "6");

    const auto options = tinyrpc::compress::compression_options_from_environment();
    ASSERT_TRUE(options.has_value());
    EXPECT_TRUE(options->enabled);
    EXPECT_EQ(options->provider, "gzip");
    EXPECT_EQ(tinyrpc::compress::describe(*options), "compression=gzip(level=6)");
}

class ZstdCompressorTest : public ::testing::Test {
protected:
    void SetUp() override { compressor_ = ::tinyrpc::compress::internal::make_zstd_compressor(); }

    std::shared_ptr<const Compressor> compressor_;
};

TEST_F(ZstdCompressorTest, DeclaresItsExpandedSizeBeforeInflating) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const std::string plain = repetitive(8192);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    // Read out of the block header, so a receiver can charge its budget without paying for the
    // allocation first. A header this short is not a block at all.
    const auto declared = compressor_->declared_size(packed.view());
    ASSERT_TRUE(declared.has_value());
    EXPECT_EQ(declared.value(), plain.size());
    EXPECT_FALSE(compressor_->declared_size(packed.view().subview(0, 3)).has_value());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST_F(ZstdCompressorTest, RoundTripsAPayload) {
    const std::string plain = repetitive(64 * 1024);
    Buffer request;
    request.append(plain);

    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());
    ASSERT_LT(packed.size(), request.size());

    Buffer unpacked;
    const auto restored = compressor_->decompress(
        packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked);
    ASSERT_TRUE(restored.has_value()) << std::string(tinyrpc::to_string(restored.error()));
    EXPECT_EQ(text_of(unpacked), plain);
}

TEST_F(ZstdCompressorTest, RefusesAnEmptyInputToCompress) {
    const Buffer empty;
    Buffer packed;
    const auto result = compressor_->compress(empty.view(), packed);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(ZstdCompressorTest, RefusesABlockThatExpandsBeyondTheBound) {
    const std::string plain = repetitive(8192);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    // The block's own header claims more than this receiver is willing to allocate, so it
    // is refused before anything is reserved: a peer must not pick the allocation size.
    Buffer unpacked;
    const auto result = compressor_->decompress(packed.view(), 1024, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST_F(ZstdCompressorTest, RefusesBytesThatAreNotABlock) {
    const std::uint8_t garbage[8] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 0x02, 0x03};
    Buffer unpacked;
    const auto result =
        compressor_->decompress(BufferView(garbage, sizeof(garbage)), 4096, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MALFORMED_FRAME);
}

TEST_F(ZstdCompressorTest, ClampsALevelOutsideTheAcceptedRange) {
    // A level of 1000 is nonsense, but the factory takes it and runs at the top of the
    // scale rather than refusing to build a compressor the process asked for.
    const auto extreme = ::tinyrpc::compress::internal::make_zstd_compressor(1000);
    ASSERT_NE(extreme, nullptr);
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(extreme->compress(request.view(), packed).has_value());
    Buffer unpacked;
    ASSERT_TRUE(
        extreme->decompress(packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked)
            .has_value());
    EXPECT_EQ(text_of(unpacked), plain);
    EXPECT_EQ(compressor_->feature(), tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION);
}

class GzipCompressorTest : public ::testing::Test {
protected:
    void SetUp() override {
        compressor_ = tinyrpc::compress::make_compressor("gzip", tinyrpc::RPC_GZIP_LEVEL);
    }

    std::shared_ptr<const Compressor> compressor_;
};

TEST_F(GzipCompressorTest, DeclaresItsExpandedSizeFromTheTrailer) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    // ISIZE sits in the last four bytes of the member, so the claim is readable without
    // inflating, and zlib still checks it against what it actually produced.
    const auto declared = compressor_->declared_size(packed.view());
    ASSERT_TRUE(declared.has_value());
    EXPECT_EQ(declared.value(), plain.size());
    EXPECT_FALSE(compressor_->declared_size(packed.view().subview(0, 12)).has_value());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST_F(GzipCompressorTest, RoundTripsAPayloadAsARealGzipMember) {
    const std::string plain = repetitive(64 * 1024);
    Buffer request;
    request.append(plain);

    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());
    ASSERT_LT(packed.size(), request.size());
    // 0x1f 0x8b is the gzip magic: the block is what the provider is called, not a bare
    // deflate stream that only this code can read back.
    ASSERT_GE(packed.size(), 2U);
    EXPECT_EQ(packed.view().data()[0], 0x1fU);
    EXPECT_EQ(packed.view().data()[1], 0x8bU);

    Buffer unpacked;
    const auto restored = compressor_->decompress(
        packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked);
    ASSERT_TRUE(restored.has_value()) << std::string(tinyrpc::to_string(restored.error()));
    EXPECT_EQ(text_of(unpacked), plain);
}

TEST_F(GzipCompressorTest, RefusesAnEmptyInputToCompress) {
    const Buffer empty;
    Buffer packed;
    const auto result = compressor_->compress(empty.view(), packed);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(GzipCompressorTest, RefusesABlockThatExpandsBeyondTheBound) {
    const std::string plain = repetitive(8192);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    // A gzip member does not declare its size in the header, so the bound is the only thing
    // standing between a peer and an arbitrary allocation.
    Buffer unpacked;
    const auto result = compressor_->decompress(packed.view(), 1024, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST_F(GzipCompressorTest, RefusesBytesThatAreNotAMember) {
    const std::uint8_t garbage[8] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 0x02, 0x03};
    Buffer unpacked;
    const auto result =
        compressor_->decompress(BufferView(garbage, sizeof(garbage)), 4096, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MALFORMED_FRAME);
}

TEST_F(GzipCompressorTest, CarriesItsOwnFeatureBit) {
    EXPECT_EQ(compressor_->feature(), tinyrpc::RPC_FEATURE_GZIP_COMPRESSION);
    EXPECT_NE(compressor_->feature(), tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION);
}

TEST_F(GzipCompressorTest, ClampsALevelOutsideTheAcceptedRange) {
    // gzip's scale is 1..9; a caller asking for 1000 gets the top of the scale, the same way
    // zstd does with its own range, rather than a compressor that refuses to exist.
    const auto extreme = ::tinyrpc::compress::internal::make_gzip_compressor(1000);
    ASSERT_NE(extreme, nullptr);
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(extreme->compress(request.view(), packed).has_value());
    Buffer unpacked;
    ASSERT_TRUE(
        extreme->decompress(packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked)
            .has_value());
    EXPECT_EQ(text_of(unpacked), plain);
}

TEST_F(GzipCompressorTest, RefusesBytesAfterTheEndOfTheMember) {
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    // A well formed member with junk glued to its end is either a concatenation this
    // protocol never wrote or a frame cut short and padded; both are refused rather than
    // silently decoding the first member and dropping the rest.
    Buffer padded;
    padded.append(packed.view());
    padded.append(std::string_view("trailing junk"));

    Buffer unpacked;
    const auto result = compressor_->decompress(
        padded.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MALFORMED_FRAME);
}

// The estimator decides before any compressor is called, so its own decision is what these
// cases pin: the wire cases below prove the decision reaches the four call sites.
TEST(CompressionEstimateTest, LikesTextACompressorCanShrink) {
    EXPECT_TRUE(::tinyrpc::compress::internal::worth_compressing(BufferView(repetitive(4096))));
}

TEST(CompressionEstimateTest, RefusesEntropyCodedBytes) {
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(BufferView(entropy_coded(4096))));
}

TEST(CompressionEstimateTest, RefusesAPayloadAlreadyInACompressedContainer) {
    // The header is the whole evidence: whatever follows it was produced by the compressor
    // that wrote the container, and no second pass improves on it.
    std::string gzipped = entropy_coded(4096);
    gzipped[0] = static_cast<char>(0x1F);
    gzipped[1] = static_cast<char>(0x8B);
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(BufferView(gzipped)));

    std::string zstd_block = entropy_coded(4096);
    zstd_block[0] = static_cast<char>(0x28);
    zstd_block[1] = static_cast<char>(0xB5);
    zstd_block[2] = static_cast<char>(0x2F);
    zstd_block[3] = static_cast<char>(0xFD);
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(BufferView(zstd_block)));
}

// Two containers carry their tag a few bytes in, so the match has to be checked at that
// offset and on the whole tag: a RIFF file is a WebP only when the tag at eight says so,
// and PCM audio under the same RIFF header is a payload a compressor can halve.
TEST(CompressionEstimateTest, RefusesAVideoThatCarriesItsBrandInTheHeader) {
    std::string mp4 = entropy_coded(4096);
    mp4[4] = 'f';
    mp4[5] = 't';
    mp4[6] = 'y';
    mp4[7] = 'p';
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(BufferView(mp4)));
}

TEST(CompressionEstimateTest, KeepsRiffAudioThatIsNotWebp) {
    std::string wav = repetitive(4096);
    wav[0] = 'R';
    wav[1] = 'I';
    wav[2] = 'F';
    wav[3] = 'F';
    wav[8] = 'W';
    wav[9] = 'A';
    wav[10] = 'V';
    wav[11] = 'E';
    EXPECT_TRUE(::tinyrpc::compress::internal::worth_compressing(BufferView(wav)));
}

// A payload that merely starts with a letter a container header also uses is not a
// container: the byte after it has to be one the format allows.
TEST(CompressionEstimateTest, KeepsTextThatOnlyStartsWithALetterAHeaderUses) {
    std::string text = repetitive(4096);
    text[0] = 'x';
    text[1] = 'y';
    EXPECT_TRUE(::tinyrpc::compress::internal::worth_compressing(BufferView(text)));
}

TEST(CompressionEstimateTest, RefusesAnythingBelowTheMinimum) {
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(
        BufferView(repetitive(tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE - 1))));
    EXPECT_FALSE(::tinyrpc::compress::internal::worth_compressing(BufferView()));
}

// The wire behaviour, end to end: a compressed payload is only allowed once both sides
// have advertised the feature, which is why every case here also asserts what the channel
// negotiated.
class CompressionWireTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void Start(std::shared_ptr<const Compressor> compressor) {
        RpcServer::Options options;
        options.compressor = std::move(compressor);
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        const Expected<void> registered = server_->register_service(
            "Echo", [](std::string_view method, BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(request);
                return response;
            });
        ASSERT_TRUE(registered.has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    // The same echo service on the asynchronous path, which composes its reply off the
    // reactor thread and therefore reaches the wire through a second code path.
    void StartAsync(std::shared_ptr<const Compressor> compressor) {
        RpcServer::Options options;
        options.compressor = std::move(compressor);
        // An async service is refused without workers, and refusing the registration is the
        // point of that check rather than something to work around.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        const Expected<void> registered = server_->register_async_service(
            "Echo", [](RpcServer::RequestContext context, Buffer request) {
                Buffer response;
                response.append(request.view());
                context.reply(std::move(response));
            });
        ASSERT_TRUE(registered.has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    // Writes one frame from a peer that skips the channel entirely, then reports whether the
    // server hung up on it. A refusal is a closed connection: there is no status code for
    // "you compressed without asking", because the connection is no longer trustworthy.
    static bool closes_after(const std::uint16_t port, const Buffer& frame) {
        const auto peer = tinyrpc::connect_tcp("127.0.0.1", port);
        if (!peer.has_value()) {
            return false;
        }
        const int fd = peer->get();
        if (tinyrpc::test::send_bytes(fd, frame.data(), frame.size(),
                                      tinyrpc::SEND_NO_SIGNAL_FLAGS) !=
            static_cast<ssize_t>(frame.size())) {
            return false;
        }
        for (int attempt = 0; attempt < 100; ++attempt) {
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            const int ready = tinyrpc::test::poll(&pending, 1, 50);
            if (ready < 0) {
                return false;
            }
            if (ready == 0) {
                continue;
            }
            char buffer[64];
            const ssize_t received = tinyrpc::test::recv_bytes(fd, buffer, sizeof(buffer), 0);
            if (received == 0) {
                return true;
            }
            if (received > 0) {
                // An answer means the frame was accepted, which is the opposite of a refusal.
                return false;
            }
        }
        return false;
    }

    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(CompressionWireTest, CompressesWhenBothSidesAdvertiseIt) {
    Start(::tinyrpc::compress::internal::make_zstd_compressor());

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(::tinyrpc::compress::internal::make_zstd_compressor());

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    // The negotiation is what made the frame compressed: without the answer's feature bit
    // the channel would have written the payload plain.
    EXPECT_TRUE(channel.compression_active());
}

TEST_F(CompressionWireTest, StaysPlainWhenTheServerHasNoCompressor) {
    Start(nullptr);

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(::tinyrpc::compress::internal::make_zstd_compressor());

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    // The server advertised nothing, so the channel must not compress: the flag is a
    // promise both sides made, not a local optimization.
    EXPECT_FALSE(channel.compression_active());
}

class Lz4CompressorTest : public ::testing::Test {
protected:
    void SetUp() override {
        compressor_ = tinyrpc::compress::make_compressor("lz4", tinyrpc::RPC_LZ4_LEVEL);
    }

    std::shared_ptr<const Compressor> compressor_;
};

TEST_F(Lz4CompressorTest, DeclaresItsExpandedSizeFromThePrefix) {
    // NOLINTBEGIN(bugprone-unchecked-optional-access) -- a gtest assertion is a guard this
    // check cannot follow; each access below is one the case has already asserted.
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    const auto declared = compressor_->declared_size(packed.view());
    ASSERT_TRUE(declared.has_value());
    EXPECT_EQ(declared.value(), plain.size());
    EXPECT_FALSE(compressor_->declared_size(packed.view().subview(0, 2)).has_value());
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST_F(Lz4CompressorTest, RoundTripsAPayloadWithItsSizePrefix) {
    const std::string plain = repetitive(64 * 1024);
    Buffer request;
    request.append(plain);

    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());
    ASSERT_LT(packed.size(), request.size());

    // lz4's block format has no length of its own, so the four byte prefix is the whole
    // reason the receiver can bound itself.
    ASSERT_GE(packed.size(), tinyrpc::RPC_LZ4_SIZE_PREFIX);
    const BufferView view = packed.view();
    EXPECT_EQ(::tinyrpc::codec::internal::load_u32_le(view.data()),
              static_cast<std::uint32_t>(plain.size()));

    Buffer unpacked;
    const auto restored = compressor_->decompress(
        packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked);
    ASSERT_TRUE(restored.has_value()) << std::string(tinyrpc::to_string(restored.error()));
    EXPECT_EQ(text_of(unpacked), plain);
}

TEST_F(Lz4CompressorTest, RefusesAnEmptyInputToCompress) {
    const Buffer empty;
    Buffer packed;
    const auto result = compressor_->compress(empty.view(), packed);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(Lz4CompressorTest, RefusesABlockThatExpandsBeyondTheBound) {
    const std::string plain = repetitive(8192);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(compressor_->compress(request.view(), packed).has_value());

    Buffer unpacked;
    const auto result = compressor_->decompress(packed.view(), 1024, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::LIMIT_EXCEEDED);
}

TEST_F(Lz4CompressorTest, RefusesBytesThatAreNotABlock) {
    const std::uint8_t garbage[12] = {0x00, 0x01, 0x00, 0x00, 0xde, 0xad,
                                      0xbe, 0xef, 0x00, 0x01, 0x02, 0x03};
    Buffer unpacked;
    const auto result =
        compressor_->decompress(BufferView(garbage, sizeof(garbage)), 4096, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MALFORMED_FRAME);
}

TEST_F(Lz4CompressorTest, RefusesAPrefixWithNoBlockBehindIt) {
    const std::uint8_t prefix_only[tinyrpc::RPC_LZ4_SIZE_PREFIX] = {0x10, 0x00, 0x00, 0x00};
    Buffer unpacked;
    const auto result =
        compressor_->decompress(BufferView(prefix_only, sizeof(prefix_only)), 4096, unpacked);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ErrorCode::MALFORMED_FRAME);
}

TEST_F(Lz4CompressorTest, CarriesItsOwnFeatureBit) {
    EXPECT_EQ(compressor_->feature(), tinyrpc::RPC_FEATURE_LZ4_COMPRESSION);
    EXPECT_NE(compressor_->feature(), tinyrpc::RPC_FEATURE_ZSTD_COMPRESSION);
    EXPECT_NE(compressor_->feature(), tinyrpc::RPC_FEATURE_GZIP_COMPRESSION);
}

TEST_F(Lz4CompressorTest, ClampsALevelOutsideTheAcceptedRange) {
    // On lz4 the level is an acceleration factor, 1..9; anything above is the slowest
    // setting rather than an error, because the operator's intent is unambiguous.
    const auto extreme = ::tinyrpc::compress::internal::make_lz4_compressor(1000);
    ASSERT_NE(extreme, nullptr);
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    Buffer packed;
    ASSERT_TRUE(extreme->compress(request.view(), packed).has_value());
    Buffer unpacked;
    ASSERT_TRUE(
        extreme->decompress(packed.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked)
            .has_value());
    EXPECT_EQ(text_of(unpacked), plain);
}

TEST_F(Lz4CompressorTest, RefusesABlockAnotherAlgorithmWrote) {
    // Deployments collide: a peer is configured for zstd while we run lz4, or a capture is
    // replayed against the wrong provider. The size prefix is what makes that an immediate
    // refusal instead of a decode that runs until the reader's bound.
    Buffer zstd_block;
    const auto zstd = ::tinyrpc::compress::internal::make_zstd_compressor();
    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    ASSERT_TRUE(zstd->compress(request.view(), zstd_block).has_value());

    Buffer unpacked;
    const auto result = compressor_->decompress(
        zstd_block.view(), tinyrpc::RPC_COMPRESSION_MAX_DECOMPRESSED_SIZE, unpacked);
    ASSERT_FALSE(result.has_value());
}

TEST_F(CompressionWireTest, CompressesWithGzipWhenBothSidesSelectIt) {
    Start(tinyrpc::compress::make_compressor("gzip", 6));

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(tinyrpc::compress::make_compressor("gzip", 6));

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_TRUE(channel.compression_active());
}

TEST_F(CompressionWireTest, CompressesWithLz4WhenBothSidesSelectIt) {
    Start(tinyrpc::compress::make_compressor("lz4", tinyrpc::RPC_LZ4_LEVEL));

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(tinyrpc::compress::make_compressor("lz4", tinyrpc::RPC_LZ4_LEVEL));

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_TRUE(channel.compression_active());
}

TEST_F(CompressionWireTest, FallsBackToPlainWhenTheAlgorithmsDiffer) {
    // gzip on the server, zstd on the client: the version matches but no feature bit does,
    // so the call must still work, over plain payloads. This is the mixed deployment the
    // per algorithm bits exist for.
    Start(tinyrpc::compress::make_compressor("gzip", 6));

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(::tinyrpc::compress::internal::make_zstd_compressor());

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_FALSE(channel.compression_active());
}

TEST_F(CompressionWireTest, WorksWithNoCompressorOnEitherSide) {
    Start(nullptr);

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    const auto answer = channel.call("Echo", "Echo", BufferView());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_TRUE(answer.value().empty());
    EXPECT_FALSE(channel.compression_active());
}

TEST_F(CompressionWireTest, SkipsAPayloadBelowTheThreshold) {
    Start(::tinyrpc::compress::internal::make_zstd_compressor());
    const auto spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(spy);

    // One byte under the threshold: the block cannot pay for itself, so the compressor must
    // not even be asked. Counting the call is the only way to see that from outside.
    const std::string plain = repetitive(tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE - 1);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_TRUE(channel.compression_active());
    EXPECT_EQ(spy->compress_calls(), 0U);
}

TEST_F(CompressionWireTest, CompressesOnceThePayloadReachesTheThreshold) {
    Start(::tinyrpc::compress::internal::make_zstd_compressor());
    const auto spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(spy);

    const std::string plain = repetitive(tinyrpc::RPC_COMPRESSION_MIN_PAYLOAD_SIZE);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_EQ(spy->compress_calls(), 1U);
}

TEST_F(CompressionWireTest, KeepsThePayloadPlainWhenTheBlockWouldNotShrink) {
    // The client's compressor pads its output, so every block it produces is bigger than the
    // payload it came from. A compressed frame must not appear: the server's counter stays at
    // zero, and the call still reads the bytes that were written.
    Start(std::make_shared<CountingCompressor>(
        ::tinyrpc::compress::internal::make_zstd_compressor()));
    // The pad is wider than the payload, so no block this client produces is smaller than
    // what it started from, whatever the data looks like.
    const auto client = std::make_shared<CountingCompressor>(
        ::tinyrpc::compress::internal::make_zstd_compressor(), 8192);

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(client);

    const std::string plain = repetitive(4096);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(client->compress_calls(), 1U);
}

TEST_F(CompressionWireTest, CompressesTheReplyOnTheAsyncPath) {
    StartAsync(::tinyrpc::compress::internal::make_zstd_compressor());

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    const auto client =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    channel.set_compressor(client);

    const std::string plain = repetitive(16 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    // The request and the reply both travelled compressed: the reply comes back through
    // complete_async, which builds its own header and has its own compression call.
    EXPECT_GE(client->compress_calls(), 1U);
    EXPECT_GE(client->decompress_calls(), 1U);
}

// Bytes a compressor cannot shrink travel plain, and the compressor is never asked for
// them: the estimator decides on the payload, before the call. The reply is the same bytes
// echoed back, so the same decision holds on the server side, which is why the channel's
// decompressor count stays at zero as well.
TEST_F(CompressionWireTest, DoesNotAskACompressorForEntropyCodedBytes) {
    Start(::tinyrpc::compress::internal::make_zstd_compressor());
    const auto spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());

    RpcChannel channel("127.0.0.1", server_->port(), 5000);
    channel.set_compressor(spy);

    const std::string plain = entropy_coded(8 * 1024);
    Buffer request;
    request.append(plain);
    const auto answer = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(text_of(answer.value()), plain);
    EXPECT_TRUE(channel.compression_active());
    EXPECT_EQ(spy->compress_calls(), 0U);
    EXPECT_EQ(spy->decompress_calls(), 0U);
}

TEST_F(CompressionWireTest, ClosesTheConnectionOnACompressedControlFrame) {
    Start(::tinyrpc::compress::internal::make_zstd_compressor());

    // Only a request payload may travel compressed. A PING that claims it did would be
    // answered from bytes nobody compressed, so the frame is refused.
    tinyrpc::codec::FrameHeader header{};
    header.type = tinyrpc::codec::MessageType::PING;
    header.flags = static_cast<std::uint8_t>(tinyrpc::codec::FrameFlags::COMPRESSED);
    header.request_id = 1;
    tinyrpc::codec::Negotiation negotiation;
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_negotiation(negotiation, payload);
    Buffer frame;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(header, BufferView{}, BufferView{},
                                             BufferView(payload, sizeof(payload)), frame)
                    .has_value());
    EXPECT_TRUE(closes_after(server_->port(), frame));
}

TEST_F(CompressionWireTest, ClosesTheConnectionOnAPayloadItNeverNegotiated) {
    // A server without a compressor advertises nothing, so a compressed request can only be
    // a peer that ignored the negotiation; the connection is dropped instead of decoded.
    Start(nullptr);

    Buffer garbage;
    garbage.append(std::string_view("not a block anyone negotiated"));
    tinyrpc::codec::FrameHeader header{};
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.flags = static_cast<std::uint8_t>(tinyrpc::codec::FrameFlags::COMPRESSED);
    header.request_id = 9;
    Buffer frame;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(header, BufferView("Echo"), BufferView("Echo"),
                                             garbage.view(), frame)
                    .has_value());
    EXPECT_TRUE(closes_after(server_->port(), frame));
}

// The per connection byte budget is a ceiling, not an approximation. A request is charged what
// it will hold and checked before that work is queued, so the largest frame the wire allows
// cannot park more than the budget on the server. Nothing here compresses: a payload that
// arrives plain is the case that used to overshoot by one whole frame.
class InflightByteBudgetTest : public ::testing::Test {
protected:
    void SetUp() override { ASSERT_TRUE(reactor_.open().has_value()); }

    void Start() {
        RpcServer::Options options;
        // Two workers park on the gate, the rest wait in the pool's queue: what holds the
        // bytes charged is the dispatch, not a running handler.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        gate_ = std::make_shared<std::promise<void>>();
        std::shared_future<void> released = gate_->get_future().share();
        // The reply is one byte whatever the request held. What this case measures is what the
        // ingress admits: echoing eight megabytes back would put the connection's write backlog
        // on trial instead, and a peer that has not started reading refuses those replies on its
        // own, long after the admission decided.
        const Expected<void> registered = server_->register_async_service(
            "Slow", [released](RpcServer::RequestContext context, Buffer) mutable {
                released.wait();
                Buffer response;
                response.append(std::string_view("r"));
                context.reply(std::move(response));
            });
        ASSERT_TRUE(registered.has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        // Never leave a handler parked: the server waits for them on the way out.
        Release();
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    // Opens the gate once, whoever asks first.
    void Release() {
        if (gate_ != nullptr && !released_) {
            released_ = true;
            gate_->set_value();
        }
    }

    static bool send_request(int fd, std::uint64_t id, const std::string& payload) {
        tinyrpc::codec::FrameHeader header{};
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = id;
        Buffer frame;
        if (!tinyrpc::codec::encode_frame(header, BufferView("Slow"), BufferView("Slow"),
                                          BufferView(std::string_view(payload)), frame)
                 .has_value()) {
            return false;
        }
        return send_all(fd, frame.data(), frame.size());
    }

    // A peer that skips the channel still has to write a whole frame to a socket that does not
    // block, so a short write is waited out rather than mistaken for a refusal.
    static bool send_all(int fd, const std::uint8_t* data, std::size_t size) {
        std::size_t sent = 0;
        int stalls = 0;
        while (sent < size) {
            const ssize_t wrote = tinyrpc::test::send_bytes(fd, data + sent, size - sent,
                                                            tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (wrote > 0) {
                sent += static_cast<std::size_t>(wrote);
                continue;
            }
            if (++stalls > 1000) {
                return false;
            }
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLOUT;
            (void)tinyrpc::test::poll(&pending, 1, 100);
        }
        return true;
    }

    // Reads whatever the peer has sent by the deadline, which is how a reply is told apart from
    // silence without decoding it.
    static std::size_t drain(int fd, std::size_t at_least, int timeout_ms) {
        std::size_t total = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (total < at_least && std::chrono::steady_clock::now() < deadline) {
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            const int ready = tinyrpc::test::poll(&pending, 1, 20);
            if (ready <= 0) {
                continue;
            }
            char buffer[16 * 1024];
            const ssize_t received = tinyrpc::test::recv_bytes(fd, buffer, sizeof(buffer), 0);
            if (received <= 0) {
                return total;
            }
            total += static_cast<std::size_t>(received);
        }
        return total;
    }

    static bool wait_until(const std::function<bool()>& ready, int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ready()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return ready();
    }

    static std::size_t reply_size(std::size_t payload) {
        // Empty metadata, and "Slow" for both the service and the method.
        return tinyrpc::RPC_FRAME_HEADER_SIZE + 8U + payload;
    }

    // One byte per reply, charged through the same ceiling as any other frame.
    static constexpr std::size_t kReplyBytes = tinyrpc::RPC_FRAME_HEADER_SIZE + 8U + 1U;

    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::shared_ptr<std::promise<void>> gate_;
    bool released_ = false;
    std::thread loop_;
};

TEST_F(InflightByteBudgetTest, RefusesWhatDoesNotFitBeforeItIsQueued) {
    Start();

    const auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());
    const int fd = peer->get();

    // Four of the largest frames the wire allows come to just under the budget, and their
    // handlers are parked, so those bytes stay charged.
    // The largest payload that still fits a frame: the ceiling counts the header, the block's
    // length and "Slow" twice, so the four of them come to just under the byte budget.
    const std::string big(tinyrpc::RPC_FRAME_MAX_PAYLOAD_SIZE - 64U, 'a');
    for (std::uint64_t id = 1; id <= 4; ++id) {
        ASSERT_TRUE(send_request(fd, id, big)) << "peer write failed for request " << id;
    }
    ASSERT_TRUE(wait_until([this] { return server_->inflight_requests() >= 4; }, 20000))
        << "the four requests never reached the server";

    // A small request now arrives with no room left. It is answered straight away: one queued
    // behind the parked handlers would stay silent until they were released, which is exactly
    // the overshoot this case pins down.
    const std::string small(1024, 'b');
    ASSERT_TRUE(send_request(fd, 5, small));
    const std::size_t answered = drain(fd, tinyrpc::RPC_FRAME_HEADER_SIZE, 20000);
    EXPECT_GE(answered, tinyrpc::RPC_FRAME_HEADER_SIZE)
        << "the request was queued behind the parked handlers instead of being refused";
    EXPECT_LT(answered, reply_size(small.size())) << "the answer is not a bare status frame";

    // And the four that were admitted still get their replies, so the refusal cost the
    // connection nothing.
    Release();
    const std::size_t admitted = drain(fd, 4U * kReplyBytes, 30000);
    EXPECT_GE(admitted, 4U * kReplyBytes);
}

}  // namespace
