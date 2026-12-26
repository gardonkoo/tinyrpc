// Peer limits: one bucket per /24 (or /64), one in-flight cap per connection, and the
// link that joins them. The key is the design: a socket is not a peer, and a limiter keyed
// by address literal is bypassed by opening a second connection.
#include "tinyrpc/rpc/peer_limit.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::governance::peer_key;
using tinyrpc::governance::PeerLimitOptions;
using tinyrpc::governance::PeerRateLimiter;
using tinyrpc::rpc::CallContext;
using tinyrpc::rpc::InterceptorChain;
using tinyrpc::rpc::make_peer_limit_interceptor;

struct Scope {
    tinyrpc::codec::FrameMetadata metadata;
    Buffer request;
    CallContext context{"Echo", "Say", metadata, request.view()};
};

Expected<Buffer> answer(std::string_view text) {
    Buffer response;
    response.append(text);
    return response;
}

// Everything in one /24 is one peer: a client that opens a hundred connections is still
// one caller, and one key per literal would make the limiter free to evade.
TEST(PeerKeyTest, AggregatesIpv4ByItsSlash24) {
    EXPECT_EQ(peer_key("10.1.2.3"), "10.1.2.0/24");
    EXPECT_EQ(peer_key("10.1.2.3"), peer_key("10.1.2.200"));
    EXPECT_NE(peer_key("10.1.2.3"), peer_key("10.1.3.4"));
}

TEST(PeerKeyTest, AggregatesIpv6ByItsSlash64) {
    EXPECT_EQ(peer_key("2001:db8:0:0:1:2:3:4"), "2001:db8::/64");
    EXPECT_EQ(peer_key("2001:db8:0:0:1:2:3:4"), peer_key("2001:db8:0:0:9:9:9:9"));
    // Two spellings of one prefix are one bucket: the key comes from the bytes, so writing the
    // address the long way buys a peer nothing.
    EXPECT_EQ(peer_key("2001:db8:0:0:1:2:3:4"),
              peer_key("2001:0db8:0000:0000:0009:0009:0009:0009"));
}

// The text has no group boundary to chop a compressed form at, which is why the key is built from
// the bytes instead: "::1" and "::2" are in one /64 and the limiter has to agree.
TEST(PeerKeyTest, AggregatesACompressedIpv6ByItsBytes) {
    EXPECT_EQ(peer_key("::1"), "::/64");
    EXPECT_EQ(peer_key("fe80::1"), "fe80::/64");
    EXPECT_EQ(peer_key("::1"), peer_key("::2"));
    EXPECT_NE(peer_key("fe80::1"), peer_key("::1"));
}

// A v4 peer that arrived over a v6 socket is that v4 peer, not a v6 block of its own; otherwise the
// same caller would be counted twice for the same traffic.
TEST(PeerKeyTest, FoldsAV4MappedAddressIntoItsSlash24) {
    EXPECT_EQ(peer_key("::ffff:10.1.2.3"), "10.1.2.0/24");
    EXPECT_EQ(peer_key("::ffff:10.1.2.3"), peer_key("10.1.2.3"));
    EXPECT_NE(peer_key("::ffff:10.1.2.3"), peer_key("::ffff:10.1.3.4"));
}

TEST(PeerKeyTest, LeavesWhatItCannotReduceAlone) {
    EXPECT_EQ(peer_key(""), "");
    EXPECT_EQ(peer_key("unix:/tmp/sock"), "unix:/tmp/sock");
    EXPECT_EQ(peer_key("example.internal"), "example.internal");
    EXPECT_EQ(peer_key("127.0.0.1"), "127.0.0.0/24");
}

PeerLimitOptions tight_options() {
    PeerLimitOptions options;
    options.rate_per_second = 1.0;
    options.burst = 2.0;
    options.max_keys = 4;
    options.max_in_flight_per_connection = 2;
    return options;
}

TEST(PeerRateLimiterTest, ShedsAPeerOverItsBurstAndLetsItBackAfterRefill) {
    PeerRateLimiter limiter(tight_options());
    EXPECT_TRUE(limiter.allow_peer("10.1.2.3", 1000));
    EXPECT_TRUE(limiter.allow_peer("10.1.2.4", 1000));
    // Same /24, so the third call draws on the same bucket and finds it empty.
    EXPECT_FALSE(limiter.allow_peer("10.1.2.5", 1000));
    EXPECT_EQ(limiter.rejected_peers(), 1U);
    // One second at one token a second, so exactly one more.
    EXPECT_TRUE(limiter.allow_peer("10.1.2.6", 2000));
    EXPECT_FALSE(limiter.allow_peer("10.1.2.7", 2000));
}

// A call that did not arrive over a counted connection has no window to charge, so it is
// not charged: a unit test or an in-process dispatch must not share one bucket with every
// other such call.
TEST(PeerRateLimiterTest, ChargesNoConnectionWindowForConnectionZero) {
    PeerRateLimiter limiter(tight_options());
    for (int index = 0; index < 100; ++index) {
        EXPECT_TRUE(limiter.allow_connection(0));
    }
    EXPECT_EQ(limiter.in_flight(0), 0U);
}

TEST(PeerRateLimiterTest, CapsOneConnectionInFlightAndGivesTheSlotBack) {
    PeerRateLimiter limiter(tight_options());
    EXPECT_TRUE(limiter.allow_connection(7));
    EXPECT_TRUE(limiter.allow_connection(7));
    EXPECT_FALSE(limiter.allow_connection(7));
    EXPECT_EQ(limiter.in_flight(7), 2U);
    limiter.release_connection(7);
    EXPECT_EQ(limiter.in_flight(7), 1U);
    EXPECT_TRUE(limiter.allow_connection(7));
    limiter.release_connection(7);
    limiter.release_connection(7);
    EXPECT_EQ(limiter.in_flight(7), 0U);
}

// Bounded because the key is chosen by the peer: an unbounded map is how a limiter becomes
// the leak it was meant to prevent.
TEST(PeerRateLimiterTest, EvictsTheLeastRecentlyUsedKey) {
    PeerRateLimiter limiter(tight_options());
    EXPECT_TRUE(limiter.allow_peer("10.0.0.1", 100));
    EXPECT_TRUE(limiter.allow_peer("10.0.1.1", 200));
    EXPECT_TRUE(limiter.allow_peer("10.0.2.1", 300));
    EXPECT_TRUE(limiter.allow_peer("10.0.3.1", 400));
    EXPECT_EQ(limiter.tracked_peers(), 4U);
    EXPECT_TRUE(limiter.allow_peer("10.0.4.1", 500));
    EXPECT_EQ(limiter.tracked_peers(), 4U);
    // The oldest, 10.0.0.0/24, is the one that went; a peer that comes back is charged as
    // a new one, which errs towards letting it in.
    EXPECT_TRUE(limiter.allow_peer("10.0.0.9", 600));
    EXPECT_EQ(limiter.tracked_peers(), 4U);
}

// Insertion order is not recency order. A peer that keeps calling must not be the bucket
// that goes because it arrived first, and an empty bucket is how that is observed from the
// outside: a survivor is still empty, a re-created one has its burst back.
TEST(PeerRateLimiterTest, KeepsThePeerThatKeptCalling) {
    PeerLimitOptions options;
    options.rate_per_second = 0.001;
    options.burst = 1.0;
    options.max_keys = 2;
    PeerRateLimiter limiter(options);
    EXPECT_TRUE(limiter.allow_peer("10.0.0.1", 0));
    EXPECT_TRUE(limiter.allow_peer("10.0.1.1", 0));
    // A refusal is still a use: the peer is here, it just has no token left.
    EXPECT_FALSE(limiter.allow_peer("10.0.0.9", 0));
    EXPECT_TRUE(limiter.allow_peer("10.0.2.1", 0));
    EXPECT_EQ(limiter.tracked_peers(), 2U);
    // 10.0.1.0/24 was the colder of the two, so it is the one that went: the /24 that was just
    // charged is still counted, and still empty.
    EXPECT_FALSE(limiter.allow_peer("10.0.0.1", 0));
    // And the one that went came back as a new bucket, with its burst intact.
    EXPECT_TRUE(limiter.allow_peer("10.0.1.9", 0));
    EXPECT_EQ(limiter.tracked_peers(), 2U);
}

TEST(PeerLimitInterceptorTest, AnswersResourceExhaustedForAShedPeer) {
    auto limiter = std::make_shared<PeerRateLimiter>(tight_options());
    InterceptorChain chain;
    chain.add(make_peer_limit_interceptor(limiter));

    Scope scope;
    scope.context.peer = "10.1.2.3";
    EXPECT_TRUE(chain.invoke(scope.context, [] { return answer("ok"); }).has_value());
    EXPECT_TRUE(chain.invoke(scope.context, [] { return answer("ok"); }).has_value());
    const auto third = chain.invoke(scope.context, [] { return answer("ok"); });
    ASSERT_FALSE(third.has_value());
    EXPECT_EQ(third.error(), ErrorCode::RESOURCE_EXHAUSTED);
}

// The connection slot is released however the chain exits, so a refusal deeper in cannot
// ratchet the cap shut.
TEST(PeerLimitInterceptorTest, ReleasesTheConnectionSlotWhenTheCallIsRefused) {
    // A generous peer bucket and a tight connection cap, so what is being measured is the
    // slot being given back and not the address being shed.
    PeerLimitOptions options = tight_options();
    options.rate_per_second = 1.0e6;
    options.burst = 1.0e6;
    auto limiter = std::make_shared<PeerRateLimiter>(options);
    InterceptorChain chain;
    chain.add(make_peer_limit_interceptor(limiter));
    chain.add([](CallContext&, const tinyrpc::rpc::Next&) {
        return Expected<Buffer>(ErrorCode::INVALID_ARGUMENT);
    });

    Scope scope;
    scope.context.peer = "10.1.2.3";
    scope.context.connection_id = 9;
    for (int index = 0; index < 10; ++index) {
        const auto outcome = chain.invoke(scope.context, [] { return answer("ok"); });
        ASSERT_FALSE(outcome.has_value());
        EXPECT_EQ(outcome.error(), ErrorCode::INVALID_ARGUMENT);
    }
    EXPECT_EQ(limiter->in_flight(9), 0U);
    EXPECT_EQ(limiter->rejected_connections(), 0U);
}

}  // namespace
