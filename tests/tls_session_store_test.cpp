// The store on its own: what it keeps, what it forgets, and the two bounds that make it finite.
//
// Nothing here opens a socket. The questions are all answerable from one object and a clock
// the test owns, which is the reason the clock is a parameter: a bound proved by sleeping is a
// bound the suite runs once and nobody trusts.

#include <gtest/gtest.h>

#include <chrono>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/net/tls/session_store.hpp"

namespace tinyrpc::tls {
namespace {

using Clock = std::chrono::steady_clock;

PeerKey key_of(std::string host, std::uint16_t port = 443, std::string name = "peer.test") {
    PeerKey key;
    key.host = std::move(host);
    key.port = port;
    key.server_name = std::move(name);
    key.alpn_offer = "h2";
    return key;
}

TEST(TlsSessionStoreTest, HandsOutMaterialOnceAndThenForgetsIt) {
    SessionStore store;
    const PeerKey key = key_of("a.test");

    store.put(key, "material-a");

    EXPECT_EQ(store.take(key), "material-a");
    EXPECT_EQ(store.take(key), "");
    EXPECT_EQ(store.size(), 0U);
    const SessionStore::Counters counters = store.counters();
    EXPECT_EQ(counters.hits, 1U);
    EXPECT_EQ(counters.misses, 1U);
}

TEST(TlsSessionStoreTest, KeepsNothingForAPeerItNeverSaw) {
    EXPECT_EQ(SessionStore().take(key_of("a.test")), "");
}

TEST(TlsSessionStoreTest, AgreesOnAPeerOnlyWhenEveryPartOfTheKeyMatches) {
    SessionStore store;
    store.put(key_of("a.test"), "material-a");

    // Each of the four parts is a different peer to this store, because each is a different
    // answer from the handshake that follows: an address, a name, a port, a protocol offer.
    EXPECT_EQ(store.take(key_of("b.test")), "");
    EXPECT_EQ(store.take(key_of("a.test", 8443)), "");
    EXPECT_EQ(store.take(key_of("a.test", 443, "other.test")), "");
    PeerKey other_offer = key_of("a.test");
    other_offer.alpn_offer = "http/1.1";
    EXPECT_EQ(store.take(other_offer), "");
    EXPECT_EQ(store.take(key_of("a.test")), "material-a");
}

TEST(TlsSessionStoreTest, DropsMaterialPastItsAgeInsteadOfOfferingIt) {
    SessionStore store;
    const PeerKey key = key_of("a.test");
    const Clock::time_point now = Clock::now();

    store.put(key, "material-a", now);

    // One second inside the window it is still offered; one second past it is gone, and the
    // entry goes with it rather than lingering until something else looks at it.
    using std::chrono::seconds;
    EXPECT_EQ(store.take(key, now + seconds(RPC_TLS_SESSION_MAX_AGE_SECONDS) - seconds(1)),
              "material-a");
    store.put(key, "material-b", now);
    EXPECT_EQ(store.take(key, now + seconds(RPC_TLS_SESSION_MAX_AGE_SECONDS) + seconds(1)), "");
    EXPECT_EQ(store.size(), 0U);
    EXPECT_EQ(store.counters().expired, 1U);
}

TEST(TlsSessionStoreTest, KeepsAtMostTheEntryBudgetAndEvictsTheSoonestToGo) {
    SessionStore store;
    const Clock::time_point now = Clock::now();
    using std::chrono::seconds;

    // One second apart, so "oldest deadline" and "first stored" are the same entry: the tie is
    // the point -- the entry closest to expiring is the one that goes.
    for (std::size_t index = 0; index < RPC_TLS_SESSION_CACHE_MAX_ENTRIES; ++index) {
        store.put(key_of("peer-" + std::to_string(index) + ".test"), "material",
                  now + seconds(index));
    }
    ASSERT_EQ(store.size(), RPC_TLS_SESSION_CACHE_MAX_ENTRIES);

    store.put(key_of("one-more.test"), "material", now + seconds(1'000));

    EXPECT_EQ(store.size(), RPC_TLS_SESSION_CACHE_MAX_ENTRIES);
    EXPECT_EQ(store.counters().evicted, 1U);
    EXPECT_EQ(store.take(key_of("peer-0.test"), now), "");
    EXPECT_EQ(store.take(key_of("one-more.test"), now), "material");
}

TEST(TlsSessionStoreTest, ReplacesTheSessionAPeerAlreadyHad) {
    SessionStore store;
    const PeerKey key = key_of("a.test");
    store.put(key, "older");
    store.put(key, "newer");

    EXPECT_EQ(store.size(), 1U);
    EXPECT_EQ(store.take(key), "newer");
}

TEST(TlsSessionStoreTest, CountsFinishedHandshakesRatherThanLookups) {
    SessionStore store;
    const PeerKey key = key_of("a.test");
    store.put(key, "material");
    (void)store.take(key);

    store.note_handshake(true);
    store.note_handshake(false);
    store.note_handshake(false);

    EXPECT_EQ(store.counters().resumed, 1U);
    EXPECT_EQ(store.counters().full, 2U);
}

}  // namespace
}  // namespace tinyrpc::tls
