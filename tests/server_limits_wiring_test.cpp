// The standard server options wire the governance links themselves. What is asserted here is
// the wiring, not the buckets: the limiter units are covered in peer_limiter_test and
// identity_limiter_test. So each case drives a real server over a real socket and asks whether
// traffic that the configured bucket should shed is actually shed.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "test_log_capture.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/peer_limit.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::governance::IdentityLimitOptions;
using tinyrpc::governance::PeerLimitOptions;
using tinyrpc::governance::PeerRateLimiter;
using tinyrpc::rpc::make_peer_limit_interceptor;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

// A server, its reactor thread and an echo service, torn down in the one order that works:
// the loop stops before the server does, because a reactor that is still running would touch
// connections the server already released.
class WiredServer {
public:
    explicit WiredServer(RpcServer::Options options) : server_(reactor_, std::move(options)) {}

    ~WiredServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    WiredServer(const WiredServer&) = delete;
    WiredServer& operator=(const WiredServer&) = delete;

    bool listen() {
        if (!reactor_.open().has_value()) {
            return false;
        }
        const Expected<void> echo = server_.register_service(
            "Echo", [](std::string_view method, BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(request);
                return response;
            });
        if (!echo.has_value()) {
            return false;
        }
        if (!server_.start("127.0.0.1", 0).has_value()) {
            return false;
        }
        loop_ = std::thread([this] { (void)reactor_.run(); });
        return true;
    }

    std::uint16_t port() const { return server_.port(); }

    // Forwarded rather than exposing the server, so a case cannot reach past the fixture and
    // tear the reactor down out of order.
    void set_metrics(tinyrpc::metrics::Registry* registry) { server_.set_metrics(registry); }
    void publish_metrics(tinyrpc::metrics::Registry& registry) const {
        server_.publish_metrics(registry);
    }

private:
    DefaultReactor reactor_;
    RpcServer server_;
    std::thread loop_;
};

// One call on its own channel. A fresh channel per call keeps the per connection in-flight cap
// out of these results: what is measured is the peer bucket, which is keyed by address.
Expected<Buffer> call_once(std::uint16_t port, std::string_view body) {
    RpcChannel channel("127.0.0.1", port, 2000);
    Buffer request;
    request.append(body);
    return channel.call("Echo", "Echo", request.view());
}

// A burst small enough that the third call is over it, and a refill slow enough that the third
// call cannot be waved through by elapsed time. One call per second of refill means a test that
// finishes in milliseconds never sees a refilled token.
PeerLimitOptions tight_peer_bucket() {
    PeerLimitOptions options;
    options.rate_per_second = 1.0;
    options.burst = 2.0;
    return options;
}

// The same bucket shape for identities, so a difference between the two cases is a difference
// in the wiring and not in the numbers.
IdentityLimitOptions tight_identity_bucket() {
    IdentityLimitOptions options;
    options.rate_per_second = 1.0;
    options.burst = 2.0;
    return options;
}

TEST(ServerLimitsWiringTest, APeerOverItsBucketIsShed) {
    RpcServer::Options options;
    options.use_peer_limit = true;
    options.peer_limit = tight_peer_bucket();
    WiredServer server(std::move(options));
    ASSERT_TRUE(server.listen());

    EXPECT_TRUE(call_once(server.port(), "first").has_value());
    EXPECT_TRUE(call_once(server.port(), "second").has_value());
    const auto shed = call_once(server.port(), "third");
    ASSERT_FALSE(shed.has_value());
    // A shed link answers RESOURCE_EXHAUSTED, and the frame status a refusal travels back in
    // has one capacity code: the caller sees OVERLOADED, the same code the per method capacity
    // link produces. That the bucket is the source is what the control case below establishes.
    EXPECT_EQ(shed.error(), ErrorCode::OVERLOADED);
}

TEST(ServerLimitsWiringTest, TurningThePeerLimitOffLeavesTheSameFloodServed) {
    // Same flood, same bucket numbers, but the server is told not to own the link. This is the
    // control for the case above: if it also shed, the shedding would be coming from somewhere
    // other than the wiring.
    RpcServer::Options options;
    options.use_peer_limit = false;
    options.peer_limit = tight_peer_bucket();
    WiredServer server(std::move(options));
    ASSERT_TRUE(server.listen());

    for (int attempt = 0; attempt < 4; ++attempt) {
        const auto served = call_once(server.port(), "flood");
        ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    }
}

TEST(ServerLimitsWiringTest, TheIdentityLimitStaysOffUntilAsked) {
    // The identity bucket is tighter than the peer one in this configuration, so a server that
    // wired it without being asked would shed where the peer bucket alone would not.
    RpcServer::Options off;
    off.peer_limit.rate_per_second = 1.0e6;
    off.peer_limit.burst = 1.0e6;
    off.identity_limit = tight_identity_bucket();
    WiredServer defaulted(std::move(off));
    ASSERT_TRUE(defaulted.listen());
    for (int attempt = 0; attempt < 4; ++attempt) {
        const auto served = call_once(defaulted.port(), "quiet");
        ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    }

    RpcServer::Options on;
    on.peer_limit.rate_per_second = 1.0e6;
    on.peer_limit.burst = 1.0e6;
    on.use_identity_limit = true;
    on.identity_limit = tight_identity_bucket();
    WiredServer asked(std::move(on));
    ASSERT_TRUE(asked.listen());
    EXPECT_TRUE(call_once(asked.port(), "first").has_value());
    EXPECT_TRUE(call_once(asked.port(), "second").has_value());
    // No auth link here, so the identity falls back to the aggregated peer key: the shed is
    // still real, it is just charged to the peer. That fallback is what makes defaulting this
    // link off the right call, since without auth it is a tighter peer bucket by another name.
    const auto shed = call_once(asked.port(), "third");
    ASSERT_FALSE(shed.has_value());
    EXPECT_EQ(shed.error(), ErrorCode::OVERLOADED);
}

TEST(ServerLimitsWiringTest, AShedPeerShowsUpInTheScrape) {
    // The refusal already reaches the caller as a status, but a status says "some capacity
    // code refused this" and nothing about which. The shed counter is the answer to "was it
    // the peer bucket, and was it the rate or the in-flight cap".
    tinyrpc::metrics::Registry registry;
    RpcServer::Options options;
    options.use_peer_limit = true;
    options.peer_limit = tight_peer_bucket();
    WiredServer server(std::move(options));
    ASSERT_TRUE(server.listen());
    server.set_metrics(&registry);

    EXPECT_TRUE(call_once(server.port(), "first").has_value());
    EXPECT_TRUE(call_once(server.port(), "second").has_value());
    ASSERT_FALSE(call_once(server.port(), "third").has_value());

    server.publish_metrics(registry);
    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("tinyrpc_rpc_peer_shed_total{reason=\"rate\"} 1"), std::string::npos)
        << rendered;
}

TEST(ServerLimitsWiringTest, TheWiredGaugeTellsOffFromIdle) {
    // A counter cannot answer this: a shed that is off and a shed that has not fired both
    // report zero. Both links are reported either way, so the zero is a statement.
    tinyrpc::metrics::Registry registry;
    RpcServer::Options off;
    off.use_peer_limit = false;
    WiredServer quiet(std::move(off));
    ASSERT_TRUE(quiet.listen());
    quiet.set_metrics(&registry);
    quiet.publish_metrics(registry);
    const std::string quiet_scrape = registry.render();
    EXPECT_NE(quiet_scrape.find("tinyrpc_rpc_governance_builtin_wired{link=\"governance.peer_"
                                "limit\"} 0"),
              std::string::npos)
        << quiet_scrape;
    // The identity link is off by default, so its zero is reported too rather than omitted.
    EXPECT_NE(quiet_scrape.find("tinyrpc_rpc_governance_builtin_wired{link=\"governance.identity_"
                                "limit\"} 0"),
              std::string::npos)
        << quiet_scrape;

    tinyrpc::metrics::Registry wired_registry;
    RpcServer::Options wired;
    wired.use_peer_limit = true;
    WiredServer shedder(std::move(wired));
    ASSERT_TRUE(shedder.listen());
    shedder.set_metrics(&wired_registry);
    shedder.publish_metrics(wired_registry);
    EXPECT_NE(wired_registry.render().find("tinyrpc_rpc_governance_builtin_wired{link=\"governance."
                                           "peer_limit\"} 1"),
              std::string::npos)
        << wired_registry.render();
}

TEST(ServerLimitsWiringTest, AHandWiredPeerLimitAndTheDefaultWiringAreRefusedAtStart) {
    // Two peer buckets over one stream would each see half the calls and shed at twice the
    // configured rate, so the server refuses the combination instead of picking one silently.
    auto limiter = std::make_shared<PeerRateLimiter>(PeerLimitOptions{});
    RpcServer::Options options;
    options.use_peer_limit = true;
    options.interceptors.add(make_peer_limit_interceptor(limiter));

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, BufferView) -> Expected<Buffer> {
                                          Buffer response;
                                          response.append(std::string_view("ok"));
                                          return response;
                                      })
                    .has_value());

    const Expected<void> started = server.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::ALREADY_EXISTS);
}

// How many times needle appears in text.
std::size_t count_occurrences(const std::string& text, std::string_view needle) {
    std::size_t total = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos;
         at = text.find(needle, at + needle.size())) {
        ++total;
    }
    return total;
}

// The numbers carried by the rolled-up lines the gate writes: the digits that follow needle.
std::uint64_t rolled_up_total(const std::string& text, std::string_view needle) {
    std::uint64_t total = 0;
    for (std::size_t at = text.find(needle); at != std::string::npos;
         at = text.find(needle, at + needle.size())) {
        total += std::strtoull(text.c_str() + at + needle.size(), nullptr, 10);
    }
    return total;
}

TEST(ServerLimitsWiringTest, AFloodOfRefusalsCostsAWindowOfLinesNotACall) {
    // A shed fires once per call, so a line per refusal means a line per call -- that is what
    // filled the CI runner's memory when the benchmark met a shedding server. The gate keeps the
    // first refusal of each window and reports the rest as a count, so the accounting here is
    // total: the lines that survived plus the counts that were rolled up are every refusal that
    // happened. Nothing is lost, only moved out of the per call path.
    tinyrpc::test::LogSinkGuard capture("shed-flood");
    ASSERT_TRUE(capture.ok());

    RpcServer::Options options;
    options.use_peer_limit = true;
    PeerLimitOptions bucket = tight_peer_bucket();
    bucket.burst = 8.0;
    // One token per hundred seconds: a case that cracks a second open under a sanitizer or a
    // coverage build cannot be handed a refill, so the count of served calls stays eight and
    // the accounting below stays exact. The wall clock is not part of this assertion.
    bucket.rate_per_second = 0.01;
    options.peer_limit = bucket;

    int refused = 0;
    {
        WiredServer server(std::move(options));
        ASSERT_TRUE(server.listen());
        for (int attempt = 0; attempt < 120; ++attempt) {
            if (!call_once(server.port(), "flood").has_value()) {
                ++refused;
            }
        }
    }
    ASSERT_GE(refused, 110) << "eight tokens to start, and a refill far too slow to matter";

    const std::string text = capture.text();
    const std::size_t lines = count_occurrences(text, "failed: RESOURCE_EXHAUSTED");
    const std::uint64_t rolled = rolled_up_total(text, "refused request: ");
    EXPECT_LE(lines, 2U) << "one line per window, and this case spans at most two:\n" << text;
    EXPECT_EQ(static_cast<std::uint64_t>(lines) + rolled, static_cast<std::uint64_t>(refused))
        << "every refusal is either a line or part of a count:\n"
        << text;
}

TEST(ServerLimitsWiringTest, AFailureThatIsNotACapacityRefusalKeepsALinePerCall) {
    // The other half of the rule: a defect is not traffic. Five calls that fail for the same
    // reason are five lines, because the deployment has to be able to count them without
    // guessing what a window hid.
    tinyrpc::test::LogSinkGuard capture("defect-lines");
    ASSERT_TRUE(capture.ok());

    WiredServer server(RpcServer::Options{});
    ASSERT_TRUE(server.listen());

    for (int attempt = 0; attempt < 5; ++attempt) {
        RpcChannel channel("127.0.0.1", server.port(), 2000);
        Buffer request;
        request.append(std::string_view("body"));
        const Expected<Buffer> reply = channel.call("Echo", "Missing", request.view());
        ASSERT_FALSE(reply.has_value());
        ASSERT_EQ(reply.error(), ErrorCode::METHOD_NOT_FOUND);
    }

    const std::string text = capture.text();
    EXPECT_EQ(count_occurrences(text, "failed: METHOD_NOT_FOUND"), 5U) << text;
    EXPECT_EQ(count_occurrences(text, "refused request:"), 0U)
        << "nothing was refused for capacity, so nothing is rolled up:\n"
        << text;
}

}  // namespace
