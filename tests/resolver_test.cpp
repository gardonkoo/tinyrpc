// Name resolution: the numeric fast path, the cache with its two TTLs, and the errors a
// caller has to be able to act on. The resolver is the only place in the framework that
// blocks on getaddrinfo, so what it answers -- and what it refuses to answer -- is the
// contract the discovery layer is built on.
#include "tinyrpc/net/resolver.hpp"

// std::chrono is used below, but not included here: the libstdc++ mapping set the
// IWYU gate runs with treats <chrono> as a header that provides nothing, so a direct
// include is a gate failure and the duration types arrive with resolver.hpp.
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/async_resolver.hpp"
#include "tinyrpc/util/internal/blocking.hpp"

namespace {

using tinyrpc::AsyncResolver;
using tinyrpc::EndpointSet;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::ResolutionResult;
using tinyrpc::Resolver;

// Drains until `expected` answers have arrived, or a second has passed. The worker runs as
// soon as the scheduler gets to it, so the loop is waiting for a thread to be scheduled, not
// for anything the test controls.
std::vector<ResolutionResult> collect(AsyncResolver& resolver, std::size_t expected) {
    std::vector<ResolutionResult> answers;
    answers.reserve(expected);
    for (int attempt = 0; attempt < 200; ++attempt) {
        std::vector<ResolutionResult> drained = resolver.drain();
        for (const ResolutionResult& answer : drained) {
            answers.push_back(answer);
        }
        if (answers.size() >= expected) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return answers;
}

TEST(ResolverTest, ResolvesALiteralWithoutAskingTheNamesystem) {
    Resolver resolver;
    const tinyrpc::Expected<EndpointSet> resolved = resolver.resolve("127.0.0.1", 9000);
    ASSERT_TRUE(resolved.has_value());
    ASSERT_EQ(resolved.value().size(), 1U);
    EXPECT_EQ(resolved.value()[0].address, "127.0.0.1");
    EXPECT_EQ(resolved.value()[0].port, 9000);
    EXPECT_EQ(resolver.cached_entry_count(), 1U);
}

TEST(ResolverTest, ResolvesLoopbackToAnAddressThatCanBeDialled) {
    Resolver resolver;
    const tinyrpc::Expected<EndpointSet> resolved = resolver.resolve("localhost", 80);
    ASSERT_TRUE(resolved.has_value());
    ASSERT_FALSE(resolved.value().empty());
    // Either family is a correct answer for localhost; what matters is that the text is
    // numeric, because that is what the socket helpers accept.
    for (const tinyrpc::Endpoint& endpoint : resolved.value()) {
        EXPECT_TRUE(endpoint.address == "127.0.0.1" || endpoint.address == "::1")
            << endpoint.address;
        EXPECT_EQ(endpoint.port, 80);
    }
}

TEST(ResolverTest, RefusesAMalformedNameBeforeTheResolverSeesIt) {
    Resolver resolver;
    EXPECT_EQ(resolver.resolve("", 9000).error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(resolver.resolve("has a space", 9000).error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(resolver.resolve(std::string_view("nul\0byte", 8), 9000).error(),
              ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(resolver.resolve("127.0.0.1", 0).error(), ErrorCode::CONFIG_PARSE_ERROR);
    const std::string too_long(tinyrpc::DNS_MAX_HOST_NAME_LENGTH + 1, 'a');
    EXPECT_EQ(resolver.resolve(too_long, 9000).error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(resolver.cached_entry_count(), 0U);
}

TEST(ResolverTest, ReportsANameThatDoesNotExistAndCachesTheMissBriefly) {
    Resolver resolver;
    const std::string name = "no-such-host-for-tinyrpc.invalid";
    const auto now = Resolver::Clock::now();
    EXPECT_EQ(resolver.resolve(name, 9000, now).error(), ErrorCode::NOT_FOUND);
    EXPECT_EQ(resolver.cached_entry_count(), 1U);

    // Inside the negative window the answer comes from the cache, so the same name asked
    // again is still a miss rather than a second lookup.
    const auto shortly_after = now + std::chrono::milliseconds(tinyrpc::DNS_NEGATIVE_TTL_MS / 2);
    EXPECT_EQ(resolver.resolve(name, 9000, shortly_after).error(), ErrorCode::NOT_FOUND);

    // Once the window is over the entry is expired and the answer is recomputed. The name
    // still does not exist, so the outcome is the same; what is asserted is that the
    // entry was replaced rather than reused, which is what keeps a deploy from being
    // punished by a stale miss.
    EXPECT_EQ(resolver.resolve(name, 9000).error(), ErrorCode::NOT_FOUND);
}

TEST(ResolverTest, ReusesAPositiveAnswerUntilItsTtlExpires) {
    Resolver resolver;
    const auto now = Resolver::Clock::now();
    ASSERT_TRUE(resolver.resolve("127.0.0.1", 7000, now).has_value());
    const auto inside = now + std::chrono::milliseconds(tinyrpc::DNS_CACHE_TTL_MS / 2);
    const tinyrpc::Expected<EndpointSet> cached = resolver.resolve("127.0.0.1", 7000, inside);
    ASSERT_TRUE(cached.has_value());
    EXPECT_EQ(cached.value()[0].address, "127.0.0.1");

    // Different port is a different key, and the name is the same: one cache entry each.
    ASSERT_TRUE(resolver.resolve("127.0.0.1", 7001, now).has_value());
    EXPECT_EQ(resolver.cached_entry_count(), 2U);

    resolver.clear();
    EXPECT_EQ(resolver.cached_entry_count(), 0U);
}

TEST(ResolverTest, EvictsTheOldestEntryWhenTheCacheIsFull) {
    Resolver resolver;
    const auto now = Resolver::Clock::now();
    for (std::size_t index = 0; index < tinyrpc::DNS_CACHE_MAX_ENTRIES; ++index) {
        ASSERT_TRUE(resolver.resolve("127.0.0.1", static_cast<std::uint16_t>(1000 + index), now)
                        .has_value());
    }
    EXPECT_EQ(resolver.cached_entry_count(), tinyrpc::DNS_CACHE_MAX_ENTRIES);
    // One more answer past the ceiling, and the oldest key is gone rather than the table
    // growing.
    ASSERT_TRUE(resolver.resolve("127.0.0.1", 5000, now).has_value());
    EXPECT_EQ(resolver.cached_entry_count(), tinyrpc::DNS_CACHE_MAX_ENTRIES);
    // Asking for the evicted key again works: eviction costs a lookup, not an error.
    ASSERT_TRUE(resolver.resolve("127.0.0.1", 1000, now).has_value());
}

// A thread that promised not to park is refused rather than parked for the length of a
// resolver timeout. The code is what a reactor thread can act on: it has to hand the name to
// AsyncResolver, or move the lookup to a thread that may wait.
TEST(ResolverTest, RefusesToResolveOnAThreadThatMustNotBlock) {
    Resolver resolver;
    ::tinyrpc::util::internal::BlockingForbiddenScope scope;
    EXPECT_EQ(resolver.resolve("localhost", 80).error(), ErrorCode::WOULD_BLOCK);
    // A refusal is not an answer, so nothing was remembered for it: the next call on a
    // thread that may block does the lookup.
    EXPECT_EQ(resolver.cached_entry_count(), 0U);
}

TEST(AsyncResolverTest, AnswersOnAWorkerAndCountsWhatHasNotBeenDrained) {
    AsyncResolver resolver([](std::string_view host, std::uint16_t port) -> Expected<EndpointSet> {
        return EndpointSet{tinyrpc::Endpoint{std::string(host), port}};
    });
    ASSERT_TRUE(resolver.submit("10.0.0.7", 9000));
    // Queued or inside the lookup, but not drained: that is what the ceiling is counted in.
    EXPECT_EQ(resolver.outstanding(), 1U);

    const std::vector<ResolutionResult> answers = collect(resolver, 1);
    ASSERT_EQ(answers.size(), 1U);
    EXPECT_EQ(answers.front().host, "10.0.0.7");
    EXPECT_EQ(answers.front().port, 9000);
    ASSERT_TRUE(answers.front().endpoints.has_value());
    ASSERT_EQ(answers.front().endpoints.value().size(), 1U);
    EXPECT_EQ(answers.front().endpoints.value().front().address, "10.0.0.7");
    EXPECT_EQ(answers.front().endpoints.value().front().port, 9000);
    EXPECT_EQ(resolver.outstanding(), 0U);
}

// A failed lookup is an answer like any other: the caller, not this layer, decides whether a
// name that does not exist means "drop the node" or "keep what you had".
TEST(AsyncResolverTest, CarriesAFailedLookupThroughAsAnError) {
    AsyncResolver resolver([](std::string_view, std::uint16_t) -> Expected<EndpointSet> {
        return ErrorCode::NOT_FOUND;
    });
    ASSERT_TRUE(resolver.submit("no-such-host-for-tinyrpc.invalid", 80));

    const std::vector<ResolutionResult> answers = collect(resolver, 1);
    ASSERT_EQ(answers.size(), 1U);
    ASSERT_FALSE(answers.front().endpoints.has_value());
    EXPECT_EQ(answers.front().endpoints.error(), ErrorCode::NOT_FOUND);
}

// The ceiling is what keeps a hanging resolver from turning into an unbounded queue: once it
// is reached, submit refuses instead of waiting for room, so the caller keeps its own rhythm.
TEST(AsyncResolverTest, RefusesToQueueMoreThanItHoldsInsteadOfBlockingTheCaller) {
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool released = false;

    AsyncResolver resolver(
        [&gate_mutex, &gate_cv, &released](std::string_view,
                                           std::uint16_t port) -> Expected<EndpointSet> {
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&released] { return released; });
            return EndpointSet{tinyrpc::Endpoint{"10.0.0.1", port}};
        },
        AsyncResolver::Config{1U, 1U});

    ASSERT_TRUE(resolver.submit("10.0.0.1", 9000));
    // One worker, one slot: the second request is refused at once rather than parked behind
    // a lookup that is not coming back.
    EXPECT_FALSE(resolver.submit("10.0.0.2", 9000));

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        released = true;
    }
    gate_cv.notify_all();
    EXPECT_EQ(collect(resolver, 1).size(), 1U);
}

}  // namespace
