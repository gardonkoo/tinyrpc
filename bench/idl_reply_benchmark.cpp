#include <benchmark/benchmark.h>

#include <cstddef>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>

#include "borrowed.idl.hpp"
#include "borrowed.idl.server.hpp"

#include "allocation_counter.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::Expected;

// Each string field carries 64 bytes: big enough to matter on the wire, small enough that the
// reply stays inside a buffer grown once.
constexpr std::size_t TEXT_SIZE = 64;

std::string load_idl(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

tinyrpc::idl::Schema& borrowed_schema() {
    static tinyrpc::idl::Schema schema;
    return schema;
}

// Both methods answer the same way; the only difference between the messages they take is the
// `[borrowed = true]` annotation on `note` and `blob`.
class BorrowedServiceImpl : public demo::borrowed::BorrowedService {
public:
    Expected<demo::borrowed::BorrowedRequest> Echo(
        const demo::borrowed::BorrowedRequest& request) override {
        demo::borrowed::BorrowedRequest response;
        response.text = "pong:" + request.text;
        response.note = request.note;
        return response;
    }

    Expected<demo::borrowed::OwnedRequest> EchoOwned(
        const demo::borrowed::OwnedRequest& request) override {
        demo::borrowed::OwnedRequest response;
        response.text = "pong:" + request.text;
        response.note = request.note;
        return response;
    }
};

void report(benchmark::State& state, const char* label, std::size_t allocated,
            std::size_t replies) {
    state.SetLabel(label);
    state.counters["allocs_per_reply"] =
        replies == 0 ? 0.0 : static_cast<double>(allocated) / static_cast<double>(replies);
}

// A field without the option is copied out of the request into the handler's struct and back
// into the message that encodes the reply.
void bm_idl_reply_allocations_owned(benchmark::State& state) {
    static const bool ready =
        tinyrpc::idl::parse_idl(load_idl(TINYRPC_BENCH_BORROWED_IDL_PATH), borrowed_schema())
            .has_value();
    if (!ready) {
        state.SkipWithError("failed to parse borrowed.idl");
        return;
    }
    static BorrowedServiceImpl service;
    static demo::borrowed::BorrowedServiceDispatcher dispatcher(service, borrowed_schema());

    const std::string note(TEXT_SIZE, 'n');
    demo::borrowed::OwnedRequest request;
    request.text = std::string(TEXT_SIZE, 'x');
    request.note = note;
    Buffer payload;
    if (!demo::borrowed::encode(request, borrowed_schema(), payload).has_value()) {
        state.SkipWithError("failed to encode the request");
        return;
    }

    Buffer out;
    {
        // The first call is what gives the output buffer its capacity; measuring it would
        // report the growth instead of the cost of a reply.
        const auto warmup = dispatcher.dispatch_into("EchoOwned", payload.view(), out);
        if (!warmup.has_value()) {
            state.SkipWithError("warmup call failed");
            return;
        }
    }

    std::size_t allocated = 0;
    std::size_t replies = 0;
    for (auto _ : state) {
        const std::size_t before = bench_count::allocations();
        const auto served = dispatcher.dispatch_into("EchoOwned", payload.view(), out);
        const std::size_t after = bench_count::allocations();
        if (!served.has_value()) {
            state.SkipWithError("echo call failed");
            break;
        }
        allocated += after - before;
        ++replies;
        benchmark::DoNotOptimize(out.data());
    }
    report(state, "64B text and note, no annotation", allocated, replies);
}

// The same call and the same reply size, with `note` annotated: the handler reads the request
// bytes where they are instead of owning a copy of them.
void bm_idl_reply_allocations_borrowed(benchmark::State& state) {
    static const bool ready =
        tinyrpc::idl::parse_idl(load_idl(TINYRPC_BENCH_BORROWED_IDL_PATH), borrowed_schema())
            .has_value();
    if (!ready) {
        state.SkipWithError("failed to parse borrowed.idl");
        return;
    }
    static BorrowedServiceImpl service;
    static demo::borrowed::BorrowedServiceDispatcher dispatcher(service, borrowed_schema());

    const std::string note(TEXT_SIZE, 'n');
    demo::borrowed::BorrowedRequest request;
    request.text = std::string(TEXT_SIZE, 'x');
    request.note = std::string_view(note);
    Buffer payload;
    if (!demo::borrowed::encode(request, borrowed_schema(), payload).has_value()) {
        state.SkipWithError("failed to encode the request");
        return;
    }

    Buffer out;
    {
        const auto warmup = dispatcher.dispatch_into("Echo", payload.view(), out);
        if (!warmup.has_value()) {
            state.SkipWithError("warmup call failed");
            return;
        }
    }

    std::size_t allocated = 0;
    std::size_t replies = 0;
    for (auto _ : state) {
        const std::size_t before = bench_count::allocations();
        const auto served = dispatcher.dispatch_into("Echo", payload.view(), out);
        const std::size_t after = bench_count::allocations();
        if (!served.has_value()) {
            state.SkipWithError("echo call failed");
            break;
        }
        allocated += after - before;
        ++replies;
        benchmark::DoNotOptimize(out.data());
    }
    report(state, "64B text and note, note borrowed", allocated, replies);
}

// What one generated stub allocates to answer. The pair is the point: the same service, the same
// reply size, one annotation apart, so the difference between them is the field option.
BENCHMARK(bm_idl_reply_allocations_owned);
BENCHMARK(bm_idl_reply_allocations_borrowed);

}  // namespace
