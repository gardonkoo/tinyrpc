#include <benchmark/benchmark.h>

#include <cstdint>
#include <string>
#include <string_view>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;

constexpr std::uint64_t BENCHMARK_VARINT_VALUE = 0x0123456789ULL;

void bm_varint_encode(benchmark::State& state) {
    Buffer buffer;
    buffer.reserve(16);
    for (auto _ : state) {
        buffer.clear();
        ::tinyrpc::codec::internal::append_varint(BENCHMARK_VARINT_VALUE, buffer);
        benchmark::DoNotOptimize(buffer.data());
        benchmark::ClobberMemory();
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(buffer.size()));
}
BENCHMARK(bm_varint_encode);

void bm_varint_decode(benchmark::State& state) {
    Buffer buffer;
    ::tinyrpc::codec::internal::append_varint(BENCHMARK_VARINT_VALUE, buffer);
    const BufferView input = buffer.view();

    for (auto _ : state) {
        std::uint64_t value = 0;
        const auto consumed = ::tinyrpc::codec::internal::decode_varint(input, value);
        benchmark::DoNotOptimize(value);
        benchmark::DoNotOptimize(consumed.has_value());
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(input.size()));
}
BENCHMARK(bm_varint_decode);

void bm_frame_encode(benchmark::State& state) {
    const std::string payload(256, 'p');
    const BufferView service("demo.EchoService");
    const BufferView method("Echo");
    const BufferView body{std::string_view(payload)};

    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = 1;

    Buffer output;
    output.reserve(512);
    for (auto _ : state) {
        output.clear();
        const auto encoded = tinyrpc::codec::encode_frame(header, service, method, body, output);
        benchmark::DoNotOptimize(encoded.has_value());
        benchmark::DoNotOptimize(output.data());
        benchmark::ClobberMemory();
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(output.size()));
}
BENCHMARK(bm_frame_encode);

void bm_frame_decode(benchmark::State& state) {
    const std::string payload(256, 'p');
    Buffer encoded;
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = 1;
    const auto encode_result =
        tinyrpc::codec::encode_frame(header, BufferView("demo.EchoService"), BufferView("Echo"),
                                     BufferView{std::string_view(payload)}, encoded);
    if (!encode_result) {
        state.SkipWithError("failed to encode benchmark frame");
        return;
    }
    const BufferView input = encoded.view();

    for (auto _ : state) {
        const auto decoded = tinyrpc::codec::decode_frame(input);
        if (decoded) {
            benchmark::DoNotOptimize(decoded.value().payload.size());
        }
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(input.size()));
}
BENCHMARK(bm_frame_decode);

}  // namespace

BENCHMARK_MAIN();
