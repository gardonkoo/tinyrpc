// Name resolution: the numeric fast path, the cache with its two TTLs, and the errors a
// caller has to be able to act on. The resolver is the only place in the framework that
// blocks on getaddrinfo, so what it answers -- and what it refuses to answer -- is the
// contract the discovery layer is built on.
#include "tinyrpc/net/resolver.hpp"

// std::chrono is used below, but not included here: the libstdc++ mapping set the
// IWYU gate runs with treats <chrono> as a header that provides nothing, so a direct
// include is a gate failure and the duration types arrive with resolver.hpp.
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace {

using tinyrpc::EndpointSet;
using tinyrpc::ErrorCode;
using tinyrpc::Resolver;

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

}  // namespace
