// Edge policy: the three questions a server asks before it lets a caller in -- how many
// sockets one address block holds, how fast one socket asks, and whether a caller that started
// a request is still sending it. The unit under test is the accounting; the wiring into the
// HTTP paths comes later.
#include "tinyrpc/governance/edge_policy.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace {

using tinyrpc::governance::EdgePolicy;
using tinyrpc::governance::EdgePolicyOptions;

EdgePolicyOptions quota_options(std::size_t per_peer) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = per_peer;
    options.max_keys = 8;
    return options;
}

// A block of addresses is one caller: a client that opens a hundred connections is still one
// peer, and a quota keyed by address literal is evaded by the second connection.
TEST(EdgePeerQuotaTest, CountsOneAggregatedPeerAndRefusesTheConnectionOverIt) {
    EdgePolicy policy(quota_options(2));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_TRUE(policy.admit_connection("10.1.2.200", 2, 1000));
    EXPECT_FALSE(policy.admit_connection("10.1.2.99", 3, 1000));
    EXPECT_EQ(policy.rejected_connections(), 1U);
    // A different block is a different caller and keeps its own quota.
    EXPECT_TRUE(policy.admit_connection("10.9.9.9", 4, 1000));
    EXPECT_EQ(policy.open_connections(), 3U);
}

TEST(EdgePeerQuotaTest, LetsThePeerBackOnceAConnectionIsReleased) {
    EdgePolicy policy(quota_options(1));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 2, 1000));
    policy.release_connection(1);
    EXPECT_EQ(policy.open_connections(), 0U);
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 2, 1000));
}

// Admitting the same id twice must charge once: a caller that re-checks on its way through
// would otherwise eat its own quota and strand the connection.
TEST(EdgePeerQuotaTest, ChargesAnIdOnceAndIgnoresASecondRelease) {
    EdgePolicy policy(quota_options(1));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 7, 1000));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 7, 1000));
    EXPECT_EQ(policy.open_connections(), 1U);
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 8, 1000));
    policy.release_connection(7);
    policy.release_connection(7);
    EXPECT_EQ(policy.open_connections(), 0U);
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 8, 1000));
}

// Nothing to charge means nothing to refuse: an unknown peer or an uncounted id must not be
// folded into one shared bucket.
TEST(EdgePeerQuotaTest, LeavesWhatItCannotCountAlone) {
    EdgePolicy policy(quota_options(1));
    EXPECT_TRUE(policy.admit_connection("", 1, 1000));
    EXPECT_TRUE(policy.admit_connection("", 2, 1000));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 0, 1000));
    EXPECT_EQ(policy.open_connections(), 0U);
    EXPECT_EQ(policy.tracked_peers(), 0U);
}

TEST(EdgeAcceptRateTest, ShedsAConnectionBurstAndRefillsTheBucket) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 0;
    options.accept_rate_per_second = 1.0;
    options.accept_burst = 1.0;
    EdgePolicy policy(options);
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 2, 1000));
    EXPECT_EQ(policy.rejected_connections(), 1U);
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 2, 2000));
}

// A burst of zero means "one second's worth of the rate" rather than "no connection at all".
TEST(EdgeAcceptRateTest, DerivesTheBurstFromTheRateWhenItIsUnset) {
    EdgePolicyOptions options;
    options.max_connections_per_peer = 0;
    options.accept_rate_per_second = 2.0;
    options.accept_burst = 0.0;
    EdgePolicy policy(options);
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 2, 1000));
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 3, 1000));
}

TEST(EdgeRequestQuotaTest, RefusesRequestsOverTheConnectionBurst) {
    EdgePolicyOptions options = quota_options(4);
    options.requests_per_second = 1.0;
    options.request_burst = 2.0;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 1000));
    EXPECT_TRUE(policy.admit_request(7, 1000));
    EXPECT_TRUE(policy.admit_request(7, 1000));
    EXPECT_FALSE(policy.admit_request(7, 1000));
    EXPECT_EQ(policy.rejected_requests(), 1U);
    EXPECT_TRUE(policy.admit_request(7, 2000));
}

TEST(EdgeRequestQuotaTest, ChargesOnlyConnectionsItAdmitted) {
    EdgePolicyOptions options;
    options.requests_per_second = 1.0;
    options.request_burst = 1.0;
    EdgePolicy policy(options);
    // No admitted connection: an in-process dispatch has no socket to protect.
    EXPECT_TRUE(policy.admit_request(7, 1000));
    EXPECT_TRUE(policy.admit_request(7, 1000));
    EXPECT_TRUE(policy.admit_request(0, 1000));
    EXPECT_EQ(policy.rejected_requests(), 0U);
}

// The budget is an average over the window, so a client that trickles a request in below the
// floor is flagged after its grace period and stays flagged: a late burst does not buy it a
// second window.
TEST(EdgeReadProgressTest, FlagsAClientThatTricklesBelowTheFloor) {
    EdgePolicyOptions options = quota_options(4);
    options.min_read_rate_bytes_per_second = 100;
    options.read_progress_grace_ms = 1000;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 500));
    policy.note_read_progress(7, 50, 1000);
    EXPECT_FALSE(policy.read_progress_violated(7, 1500));
    EXPECT_TRUE(policy.read_progress_violated(7, 2100));
    EXPECT_EQ(policy.slow_clients_closed(), 1U);
    // The verdict is latched, and the counter is not bumped again for the same connection.
    policy.note_read_progress(7, 100000, 2200);
    EXPECT_TRUE(policy.read_progress_violated(7, 2300));
    EXPECT_EQ(policy.slow_clients_closed(), 1U);
}

TEST(EdgeReadProgressTest, KeepsAClientThatMakesProgress) {
    EdgePolicyOptions options = quota_options(4);
    options.min_read_rate_bytes_per_second = 100;
    options.read_progress_grace_ms = 1000;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 0));
    policy.note_read_progress(7, 5000, 1000);
    policy.note_read_progress(7, 5000, 2000);
    EXPECT_FALSE(policy.read_progress_violated(7, 3000));
    EXPECT_EQ(policy.slow_clients_closed(), 0U);
}

TEST(EdgeReadProgressTest, StaysQuietWhenDisabledOrBeforeTheGrace) {
    EdgePolicyOptions conservative = quota_options(4);
    conservative.read_progress_grace_ms = 5000;
    EdgePolicy quiet(conservative);
    ASSERT_TRUE(quiet.admit_connection("10.1.2.3", 7, 500));
    // No budget: a client that sends its first byte and then nothing is not judged at all.
    EXPECT_FALSE(quiet.read_progress_violated(7, 600000));

    EdgePolicyOptions strict = conservative;
    strict.min_read_rate_bytes_per_second = 1000;
    EdgePolicy policy(strict);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 500));
    policy.note_read_progress(7, 1, 1000);
    EXPECT_FALSE(policy.read_progress_violated(7, 3000));
    EXPECT_TRUE(policy.read_progress_violated(7, 6000));
}

// A window spans one transfer. A keep-alive client that answers a reply and comes back later must
// be judged on what it sends when it comes back: with the cumulative average, a hundred bytes and
// then forty seconds of silence reads as a few bytes per second, and the budget would close a peer
// that never misbehaved.
TEST(EdgeReadProgressTest, RestartsTheWindowBetweenTransfers) {
    EdgePolicyOptions options = quota_options(4);
    options.min_read_rate_bytes_per_second = 1000;
    options.read_progress_grace_ms = 1000;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 0));
    policy.note_read_progress(7, 200, 1000);
    policy.restart_read_window(7, 41000);
    policy.note_read_progress(7, 4000, 41000);
    // Four kilobytes in the one second the new window has run: far above the floor, and the forty
    // seconds before it are not part of the question any more.
    EXPECT_FALSE(policy.read_progress_violated(7, 42000));
    EXPECT_EQ(policy.slow_clients_closed(), 0U);
}

// The restart reopens the window, not the question. A peer judged slow once is closed by whoever
// asked, so a restart that cleared the latch would only matter to a caller that failed to -- and
// would quietly turn the budget into something a peer can answer by pacing itself once.
TEST(EdgeReadProgressTest, KeepsTheVerdictAcrossAWindowRestart) {
    EdgePolicyOptions options = quota_options(4);
    options.min_read_rate_bytes_per_second = 1000;
    options.read_progress_grace_ms = 1000;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 7, 0));
    policy.note_read_progress(7, 1, 1000);
    EXPECT_TRUE(policy.read_progress_violated(7, 3000));
    policy.restart_read_window(7, 4000);
    EXPECT_TRUE(policy.read_progress_violated(7, 4000));
    EXPECT_EQ(policy.slow_clients_closed(), 1U);
}

TEST(EdgeEvictionTest, KeepsTheTableBounded) {
    EdgePolicyOptions options = quota_options(1);
    options.max_keys = 2;
    EdgePolicy policy(options);
    for (std::uint64_t round = 0; round < 4; ++round) {
        const std::string peer = "10.1." + std::to_string(round) + ".3";
        ASSERT_TRUE(policy.admit_connection(peer, round + 1, 1000 + round));
        policy.release_connection(round + 1);
    }
    EXPECT_LE(policy.tracked_peers(), 2U);
}

// A peer that still holds a connection is not evictable: dropping its count would let a caller
// that is over quota buy itself back by making the table wrap around.
TEST(EdgeEvictionTest, NeverEvictsAPeerThatStillHoldsAConnection) {
    EdgePolicyOptions options = quota_options(1);
    options.max_keys = 1;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    ASSERT_TRUE(policy.admit_connection("10.9.9.9", 2, 1000));
    EXPECT_EQ(policy.tracked_peers(), 2U);
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 3, 1000));
}

// Among the peers that hold no socket, recency decides. Observed from the outside the way the
// other two tables are: a bucket that survived an eviction is still empty, one that was dropped
// and asked for again starts full.
TEST(EdgeEvictionTest, EvictsTheColdestPeerThatHoldsNoSocket) {
    EdgePolicyOptions options = quota_options(4);
    options.max_keys = 2;
    options.accept_rate_per_second = 0.001;
    options.accept_burst = 1.0;
    EdgePolicy policy(options);
    ASSERT_TRUE(policy.admit_connection("10.1.0.3", 1, 0));
    policy.release_connection(1);
    ASSERT_TRUE(policy.admit_connection("10.1.1.3", 2, 0));
    policy.release_connection(2);
    // A refusal is still a use: 10.1.0.0/24 is here, it just has no token left.
    EXPECT_FALSE(policy.admit_connection("10.1.0.9", 3, 0));
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 4, 0));
    EXPECT_EQ(policy.tracked_peers(), 2U);
    // 10.1.1.0/24 was the colder of the two, so it went: the block that was just charged is
    // still counted, and still empty.
    EXPECT_FALSE(policy.admit_connection("10.1.0.3", 5, 0));
    // And the one that went came back as a new bucket, with its token intact.
    EXPECT_TRUE(policy.admit_connection("10.1.1.3", 6, 0));
}

// A runtime change of limit is a change of limit: raising the quota admits, lowering it refuses
// the next connection.
TEST(EdgeUpdateTest, AdoptsNewConnectionLimits) {
    EdgePolicy policy(quota_options(1));
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 2, 1000));

    policy.update(quota_options(3));
    EXPECT_TRUE(policy.admit_connection("10.1.2.3", 2, 1000));

    policy.update(quota_options(1));
    EXPECT_FALSE(policy.admit_connection("10.1.2.3", 3, 1000));
}

// Turning the request quota on at runtime charges the connections already admitted, and the
// bucket starts from the new limit rather than from a stale one.
TEST(EdgeUpdateTest, AppliesARequestRateToOpenConnections) {
    EdgePolicy policy(quota_options(4));
    ASSERT_TRUE(policy.admit_connection("10.1.2.3", 1, 1000));
    EXPECT_TRUE(policy.admit_request(1, 1000));  // no quota installed yet

    EdgePolicyOptions talking = quota_options(4);
    talking.requests_per_second = 1.0;
    talking.request_burst = 1.0;
    policy.update(talking);
    EXPECT_TRUE(policy.admit_request(1, 1000));
    EXPECT_FALSE(policy.admit_request(1, 1000));
}

}  // namespace
