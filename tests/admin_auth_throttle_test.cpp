// What a wrong credential costs the caller: one source runs out of budget, a second source is not
// charged for the first one's guessing, and a correct secret is never refused because either
// budget is empty.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/internal/auth_throttle.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::http::AdminIdentity;
using tinyrpc::http::AdminRole;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;
using tinyrpc::http::HttpServer;
using tinyrpc::metrics::Registry;

std::string http_exchange(std::uint16_t port, std::string_view request) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port, 1000);
    if (!socket.has_value()) {
        return std::string();
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent =
            tinyrpc::test::send_bytes(socket->get(), request.data() + offset,
                                      request.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return std::string();
        }
        offset += static_cast<std::size_t>(sent);
    }
    std::string response;
    char chunk[1024];
    for (;;) {
        const ssize_t received = tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            response.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{};
            pending.fd = socket->get();
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }
    return response;
}

// The status code out of a raw HTTP/1 answer, or 0 when there is nothing to parse.
int status_of(const std::string& response) {
    const std::size_t space = response.find(' ');
    if (space == std::string::npos || response.size() < space + 4) {
        return 0;
    }
    return (response[space + 1] - '0') * 100 + (response[space + 2] - '0') * 10 +
           (response[space + 3] - '0');
}

// The body of a raw HTTP/1 answer, or empty when the head never ended.
std::string body_of(const std::string& response) {
    const std::size_t split = response.find("\r\n\r\n");
    if (split == std::string::npos) {
        return std::string();
    }
    return response.substr(split + 4);
}

// The throttle on its own, with the clock held still: what is under test is which bucket a charge
// lands in, not how fast a bucket refills.
TEST(AdminAuthThrottleUnitTest, SeparateSourcesDoNotSpendEachOthersBudget) {
    tinyrpc::http::internal::AuthThrottle throttle;
    const auto now = 1'000ULL;
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_TRUE(throttle.charge("10.0.0.1", now).allowed) << "attempt " << index;
    }
    EXPECT_FALSE(throttle.charge("10.0.0.1", now).allowed) << "the source bucket never emptied";
    EXPECT_TRUE(throttle.charge("10.0.0.2", now).allowed)
        << "one source spent another source's budget";
    EXPECT_EQ(throttle.tracked_sources(), 2U);
}

// The dimension that carries the whole defence against a spray: a caller that rotates its guesses
// is still one source, so new guesses buy no new budget.
TEST(AdminAuthThrottleUnitTest, RotatingTheGuessDoesNotBuyMoreBudget) {
    tinyrpc::http::internal::AuthThrottle throttle;
    const auto now = 1'000ULL;
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_TRUE(throttle.charge("10.0.0.7", now).allowed) << "attempt " << index;
    }
    EXPECT_FALSE(throttle.charge("10.0.0.7", now).allowed);
    EXPECT_EQ(throttle.tracked_sources(), 1U) << "a per-secret dimension would grow the table here";
}

// The plane-wide bucket is what bounds a spray that moves between sources, so the second source's
// headroom is finite rather than unbounded.
TEST(AdminAuthThrottleUnitTest, ThePlaneBudgetIsSharedByEverySource) {
    tinyrpc::http::internal::AuthThrottle throttle;
    const auto now = 1'000ULL;
    const int budget = static_cast<int>(tinyrpc::ADMIN_AUTH_GLOBAL_FAILURE_BURST);
    for (int index = 0; index < budget; ++index) {
        const std::string source = "10.1.0." + std::to_string(index);
        ASSERT_TRUE(throttle.charge(source, now).allowed) << "source " << source;
    }
    EXPECT_FALSE(throttle.charge("10.1.0.200", now).allowed) << "the plane bucket never emptied";
}

// A request without a peer -- built in process, or a socket the kernel would not name -- is one
// shared bucket, never a fresh bucket per request.
TEST(AdminAuthThrottleUnitTest, AnUnnamedSourceSharesOneBucket) {
    tinyrpc::http::internal::AuthThrottle throttle;
    const auto now = 1'000ULL;
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_TRUE(throttle.charge(std::string_view{}, now).allowed) << "attempt " << index;
    }
    EXPECT_FALSE(throttle.charge(std::string_view{}, now).allowed);
    EXPECT_EQ(throttle.tracked_sources(), 1U);
    EXPECT_TRUE(throttle.charge("10.0.0.9", now).allowed);
}

// Refusal is one event, not one per attempt: a guesser that keeps knocking is refused every time,
// but only the first refusal of a stretch is worth a line in the audit log -- otherwise the very
// traffic the throttle exists to stop would be the traffic that fills the log.
TEST(AdminAuthThrottleUnitTest, AStretchOfRefusalsIsAnnouncedOnce) {
    tinyrpc::http::internal::AuthThrottle throttle;
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    std::uint64_t now = 1'000ULL;
    for (int index = 0; index < burst; ++index) {
        const auto verdict = throttle.charge("10.0.0.5", now);
        ASSERT_TRUE(verdict.allowed) << "attempt " << index;
        EXPECT_TRUE(verdict.announce) << "a charged attempt is a failure worth writing down";
    }
    const auto first = throttle.charge("10.0.0.5", now);
    EXPECT_FALSE(first.allowed);
    EXPECT_TRUE(first.announce) << "the transition into refusal must be written down";
    EXPECT_FALSE(throttle.charge("10.0.0.5", now).announce)
        << "a second refused attempt in the same stretch wrote a second line";
    EXPECT_FALSE(throttle.charge("10.0.0.5", now).announce);

    // The stretch ends when the bucket hands out budget again, so the next refusal is news again.
    now += 2'000ULL;
    EXPECT_TRUE(throttle.charge("10.0.0.5", now).allowed);
    const auto again = throttle.charge("10.0.0.5", now);
    EXPECT_FALSE(again.allowed);
    EXPECT_TRUE(again.announce) << "a new stretch of refusals went unannounced";
}

// The seam the admin plane reads: a request that arrived over a socket carries the address it
// came from, with no port, so two handlers and two tests agree on what "the peer" means.
TEST(AdminAuthThrottleUnitTest, ARequestCarriesThePeerItArrivedFrom) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    HttpServer server(reactor);
    ASSERT_TRUE(server
                    .route(tinyrpc::http::HttpMethod::GET, "/who",
                           [](const HttpRequest& request) {
                               HttpResponse response;
                               response.status = tinyrpc::http::codes::OK;
                               response.content_type = "text/plain";
                               response.body = request.peer;
                               return response;
                           })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    const std::string response =
        http_exchange(server.port(), "GET /who HTTP/1.0\r\nHost: localhost\r\n\r\n");

    reactor.stop();
    loop.join();
    server.stop();
    EXPECT_EQ(status_of(response), 200) << response;
    EXPECT_EQ(body_of(response), "127.0.0.1") << response;
}

class AdminAuthThrottleTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.identities.push_back(AdminIdentity{"reader", {"reader-token"}, AdminRole::Viewer});
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        port_ = admin_->port();
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_->stop();
    }

    // One bearer attempt against a route a viewer may read.
    int attempt(std::string_view token) {
        std::string request = "GET /admin/status HTTP/1.0\r\n";
        if (!token.empty()) {
            request += "Authorization: Bearer ";
            request += token;
            request += "\r\n";
        }
        request += "\r\n";
        return status_of(http_exchange(port_, request));
    }

    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::uint16_t port_ = 0;
    std::thread loop_;
};

// A word list against one source is bounded: the burst goes through as 401, everything after it
// is answered 429 with the hint, and both counters agree with what the client saw.
TEST_F(AdminAuthThrottleTest, AWordListFromOneSourceRunsOutOfBudget) {
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_EQ(attempt("wrong-token"), 401) << "attempt " << index;
    }
    const std::string refused = http_exchange(
        port_, "GET /admin/status HTTP/1.0\r\nAuthorization: Bearer wrong-token\r\n\r\n");
    EXPECT_EQ(status_of(refused), 429);
    EXPECT_NE(refused.find("Retry-After: 1"), std::string::npos) << refused;
    EXPECT_NE(refused.find("too_many_requests"), std::string::npos) << refused;

    EXPECT_EQ(admin_->auth_failure_count(), static_cast<std::uint64_t>(burst) + 1);
    EXPECT_EQ(admin_->auth_throttled_count(), 1U);
}

// End to end, over a real socket: once this source is out of budget, moving on to a different
// guess does not hand it a fresh one.
TEST_F(AdminAuthThrottleTest, ASpentSourceStaysSpentWhenItChangesItsGuess) {
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_EQ(attempt("wrong-token"), 401) << "attempt " << index;
    }
    EXPECT_EQ(attempt("another-wrong-token"), 429);
    EXPECT_EQ(attempt("yet-another-wrong-token"), 429);
}

// The point of charging after the comparison: a correct secret is not collateral damage. The
// throttle is armed first, then the real token is presented.
TEST_F(AdminAuthThrottleTest, ACorrectSecretIsNotRefusedByAnArmedThrottle) {
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst + 2; ++index) {
        (void)attempt("wrong-token");
    }
    ASSERT_GT(admin_->auth_throttled_count(), 0U);
    EXPECT_EQ(attempt("reader-token"), 200);
}

// Missing credentials are the same failure as a wrong one: a client that never sends a header
// must not be able to probe the plane for free.
TEST_F(AdminAuthThrottleTest, AMissingHeaderIsChargedLikeAWrongOne) {
    const int burst = static_cast<int>(tinyrpc::ADMIN_AUTH_SOURCE_FAILURE_BURST);
    for (int index = 0; index < burst; ++index) {
        ASSERT_EQ(attempt(""), 401) << "attempt " << index;
    }
    EXPECT_EQ(attempt(""), 429);
}

}  // namespace
