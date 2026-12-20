// The scheduling half of issue 40: a service that gets its own pool, accept weighted by
// load, and a reply path that encodes into a buffer the connection already owns.
#include "tinyrpc/rpc/rpc_server.hpp"

#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/accept_dispatcher.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

Buffer echo(BufferView request) {
    Buffer response;
    response.append(request);
    return response;
}

TEST(ServicePoolTest, RefusesAServiceTableLargerThanTheCeiling) {
    RpcServer::Options options;
    options.worker_count = 1;
    for (std::size_t index = 0; index <= tinyrpc::SERVER_MAX_SERVICE_POOL_COUNT; ++index) {
        options.service_workers["service-" + std::to_string(index)] = 1;
    }
    RpcServer server(1, options);
    ASSERT_TRUE(server
                    .register_async_service("Any",
                                            [](RpcServer::RequestContext context, Buffer request) {
                                                context.reply(
                                                    Expected<Buffer>(echo(request.view())));
                                            })
                    .has_value());
    // Refused instead of trimmed: five pools must not become four.
    EXPECT_FALSE(server.start("127.0.0.1", 0).has_value());
}

TEST(ServicePoolTest, RefusesAPoolWithoutWorkers) {
    RpcServer::Options options;
    options.worker_count = 0;
    options.service_workers["Slow"] = 1;
    RpcServer server(1, options);
    EXPECT_FALSE(server.start("127.0.0.1", 0).has_value());
}

TEST(ServicePoolTest, RefusesAPoolSizeOutsideItsRange) {
    RpcServer::Options options;
    options.worker_count = 2;
    options.service_workers["Zero"] = 0;
    RpcServer server(1, options);
    EXPECT_FALSE(server.start("127.0.0.1", 0).has_value());

    RpcServer::Options wide;
    wide.worker_count = 2;
    wide.service_workers["Wide"] = tinyrpc::THREAD_POOL_MAX_WORKER_COUNT + 1;
    RpcServer wide_server(1, wide);
    EXPECT_FALSE(wide_server.start("127.0.0.1", 0).has_value());
}

TEST(ServicePoolTest, RefusesAnEmptyServiceName) {
    RpcServer::Options options;
    options.worker_count = 1;
    options.service_workers[""] = 1;
    RpcServer server(1, options);
    EXPECT_FALSE(server.start("127.0.0.1", 0).has_value());
}

// The point of a pool of its own: a service that blocks every worker it has must not stop
// a different service from answering. With one worker per pool and a blocking handler on
// the isolated pool, a call to the default pool still completes.
TEST(ServicePoolTest, AnIsolatedServiceCannotStarveAnother) {
    RpcServer::Options options;
    options.worker_count = 1;
    options.service_workers["Blocking"] = 1;
    RpcServer server(1, options);

    std::promise<void> release;
    auto release_future = release.get_future().share();
    ASSERT_TRUE(server
                    .register_async_service(
                        "Blocking",
                        [release_future](RpcServer::RequestContext context, Buffer request) {
                            release_future.wait();
                            context.reply(Expected<Buffer>(echo(request.view())));
                        })
                    .has_value());
    ASSERT_TRUE(server
                    .register_async_service("Fast",
                                            [](RpcServer::RequestContext context, Buffer request) {
                                                context.reply(
                                                    Expected<Buffer>(echo(request.view())));
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    std::thread blocking([&server] {
        RpcChannel channel("127.0.0.1", server.port(), 5000);
        Buffer request;
        request.append(std::string_view("stuck"));
        (void)channel.call("Blocking", "Run", request.view());
    });
    // Long enough for the isolated pool to be busy: its only worker is inside the handler,
    // which is blocked until `release` is set below.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    RpcChannel fast("127.0.0.1", server.port(), 1000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto response = fast.call("Fast", "Run", request.view());
    release.set_value();
    blocking.join();
    server.stop();

    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->to_string(), "ping");
}

TEST(ServicePoolTest, PublishesTheIsolatedPoolAsAMetric) {
    RpcServer::Options options;
    options.worker_count = 1;
    options.service_workers["Report"] = 2;
    RpcServer server(1, options);
    tinyrpc::metrics::Registry registry;
    server.set_metrics(&registry);

    std::promise<void> release;
    auto release_future = release.get_future().share();
    ASSERT_TRUE(server
                    .register_async_service(
                        "Report",
                        [release_future](RpcServer::RequestContext context, Buffer request) {
                            release_future.wait();
                            context.reply(Expected<Buffer>(echo(request.view())));
                        })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    std::thread caller([&server] {
        RpcChannel channel("127.0.0.1", server.port(), 3000);
        Buffer request;
        request.append(std::string_view("pending"));
        (void)channel.call("Report", "Run", request.view());
    });
    // Two workers, one call: the second slot is still free and the queue is empty, so the
    // gauge settles at zero once the call is picked up. The series existing at all is what
    // the test is about -- it names the service so a scrape can tell pools apart.
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    server.publish_metrics(registry);
    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("tinyrpc_rpc_pool_pending{service=\"Report\"}"), std::string::npos)
        << rendered;

    release.set_value();
    caller.join();
    server.stop();
}

TEST(WeightedPickTest, ChoosesTheCheapestEndpoint) {
    const std::uint64_t costs[] = {4, 2, 7};
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 0, 3), 1U);
    const std::uint64_t reversed[] = {9, 8, 1};
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(reversed, 0, 3), 2U);
}

TEST(WeightedPickTest, KeepsTheCursorOnATie) {
    const std::uint64_t costs[] = {3, 3, 3};
    // Equal cost falls back to the round robin cursor, so the spread stays in turn.
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 0, 3), 0U);
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 1, 3), 1U);
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 2, 3), 2U);
}

TEST(WeightedPickTest, HandlesAnEmptyAndASingleEndpoint) {
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(nullptr, 0, 0), 0U);
    const std::uint64_t costs[] = {5};
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 4, 1), 0U);
}

TEST(WeightedPickTest, ClampsACursorOutsideTheEndpointCount) {
    const std::uint64_t costs[] = {1, 1, 1};
    // A cursor that is not a reactor index is clamped to the first one rather than read
    // outside the array.
    EXPECT_EQ(tinyrpc::net::internal::weighted_pick(costs, 5, 3), 0U);
}

// The placement rule itself: shadow observes the scored pick and keeps the cursor, weighting
// follows the pick. Both readings come from the same numbers, which is why the comparison is
// counted once and keeps its meaning in either mode.
TEST(AcceptPlacementTest, ShadowKeepsTheCursorAndReportsDisagreement) {
    const std::uint64_t costs[] = {2, 1};
    const auto shadow = tinyrpc::net::internal::place_connection(costs, 0, 2, false);
    EXPECT_EQ(shadow.reactor, 0U);
    EXPECT_FALSE(shadow.agrees);

    const auto weighted = tinyrpc::net::internal::place_connection(costs, 0, 2, true);
    EXPECT_EQ(weighted.reactor, 1U);
    EXPECT_FALSE(weighted.agrees);
}

// A tie is not a disagreement: the scored pick falls back to the cursor, so a quiet pool reads as
// fully agreed instead of diverging on every accept.
TEST(AcceptPlacementTest, ATieAgreesAndStaysOnTheCursor) {
    const std::uint64_t costs[] = {1, 1, 1};
    const auto shadow = tinyrpc::net::internal::place_connection(costs, 2, 3, false);
    EXPECT_EQ(shadow.reactor, 2U);
    EXPECT_TRUE(shadow.agrees);

    const auto weighted = tinyrpc::net::internal::place_connection(costs, 2, 3, true);
    EXPECT_EQ(weighted.reactor, 2U);
    EXPECT_TRUE(weighted.agrees);
}

// An empty pool still answers: the accept path never has to guard the endpoint count.
TEST(AcceptPlacementTest, AnEmptyPoolPlacesAtZero) {
    const auto placement = tinyrpc::net::internal::place_connection(nullptr, 0, 0, true);
    EXPECT_EQ(placement.reactor, 0U);
    EXPECT_TRUE(placement.agrees);
}

// Wiring: a weighted server spreads connections and still answers every one of them.
TEST(WeightedAcceptTest, SpreadsConnectionsAcrossReactors) {
    auto serve_eight = [](bool weighted) {
        RpcServer::Options options;
        options.accept_weighted = weighted;
        RpcServer server(2, options);
        EXPECT_TRUE(server
                        .register_service("Echo",
                                          [](std::string_view, BufferView request) {
                                              return Expected<Buffer>(echo(request));
                                          })
                        .has_value());
        if (!server.start("127.0.0.1", 0).has_value()) {
            return false;
        }
        server.start_background();
        {
            std::vector<std::unique_ptr<RpcChannel>> channels;
            for (std::size_t index = 0; index < 8; ++index) {
                channels.push_back(std::make_unique<RpcChannel>("127.0.0.1", server.port(), 2000));
            }
            for (std::unique_ptr<RpcChannel>& channel : channels) {
                Buffer request;
                request.append(std::string_view("ping"));
                const auto response = channel->call("Echo", "Echo", request.view());
                if (!response.has_value()) {
                    return false;
                }
            }
        }
        // Both reactors ended up with connections; a spread that put everything on one
        // reactor would make the weighted and the round robin case read the same.
        const std::uint64_t first = server.accepted_count(0);
        const std::uint64_t second = server.accepted_count(1);
        server.stop();
        return first > 0 && second > 0;
    };
    EXPECT_TRUE(serve_eight(false));
    EXPECT_TRUE(serve_eight(true));
}

// Opens `count` fresh connections one after another, calls Echo on each and keeps them all alive
// in `channels`. The accept loop's round robin guarantees the share each reactor ends up with,
// whatever the arrival order, which is what the placement assertions below rely on.
bool call_echo_in_turn(RpcServer& server, std::size_t count,
                       std::vector<std::unique_ptr<RpcChannel>>& channels) {
    for (std::size_t index = 0; index < count; ++index) {
        auto channel = std::make_unique<RpcChannel>("127.0.0.1", server.port(), 2000);
        Buffer request;
        request.append(std::string_view("ping"));
        if (!channel->call("Echo", "Echo", request.view()).has_value()) {
            return false;
        }
        channels.push_back(std::move(channel));
    }
    return true;
}

// The default server reads no score at all, which the comparison counters prove: they only move
// on the two non default modes.
TEST(AcceptShadowTest, TheDefaultModeReadsNoScore) {
    RpcServer::Options options;
    RpcServer server(2, options);
    tinyrpc::metrics::Registry registry;
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, BufferView request) {
                                          return Expected<Buffer>(echo(request));
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();
    {
        std::vector<std::unique_ptr<RpcChannel>> channels;
        ASSERT_TRUE(call_echo_in_turn(server, 4, channels));
        EXPECT_EQ(server.accept_comparisons(), 0U);
        EXPECT_EQ(server.accept_divergences(), 0U);
        server.publish_metrics(registry);
        const std::string rendered = registry.render();
        EXPECT_NE(rendered.find("tinyrpc_server_accept_mode{mode=\"round_robin\"}"),
                  std::string::npos)
            << rendered;
        EXPECT_EQ(rendered.find("tinyrpc_rpc_accept_divergence_total"), std::string::npos)
            << rendered;
    }
    server.stop();
}

// Shadow keeps the round robin placement, counts every accept it scored, and publishes both the
// load it ranked by and the rule in force. A balanced pool agrees by construction, so the
// disagreement itself is covered by AcceptPlacementTest instead of being staged over sockets.
TEST(AcceptShadowTest, ShadowKeepsRoundRobinAndCountsEveryAccept) {
    RpcServer::Options options;
    options.accept_shadow = true;
    RpcServer server(2, options);
    tinyrpc::metrics::Registry registry;
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, BufferView request) {
                                          return Expected<Buffer>(echo(request));
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();
    {
        std::vector<std::unique_ptr<RpcChannel>> channels;
        ASSERT_TRUE(call_echo_in_turn(server, 4, channels));
        // Round robin still owns the decision: four accepts, two per reactor.
        EXPECT_EQ(server.accepted_count(0), 2U);
        EXPECT_EQ(server.accepted_count(1), 2U);
        EXPECT_EQ(server.accept_comparisons(), 4U);
        EXPECT_EQ(server.accept_divergences(), 0U);

        server.publish_metrics(registry);
        const std::string rendered = registry.render();
        EXPECT_NE(rendered.find("tinyrpc_server_accept_mode{mode=\"shadow\"}"), std::string::npos)
            << rendered;
        // The gauge names the reactor, not only the listening address: every reactor in the
        // pool answers on one address, so without that label they would render as one series.
        EXPECT_NE(rendered.find("tinyrpc_server_reactor_load{endpoint="), std::string::npos)
            << rendered;
        EXPECT_NE(rendered.find("tinyrpc_rpc_accept_divergence_total{outcome=\"agree\"} 4"),
                  std::string::npos)
            << rendered;
        EXPECT_EQ(rendered.find("outcome=\"diverged\""), std::string::npos) << rendered;
    }
    server.stop();
}

// Weighting already decides by score, so shadow on top of it must neither skip the comparison nor
// read the scores twice. Weighting keeps the cursor near optimal, so a pool this quiet is moved
// by nothing: exactly the shape of the two options overlapping.
TEST(AcceptShadowTest, WeightingKeepsCountingTheComparison) {
    RpcServer::Options options;
    options.accept_weighted = true;
    options.accept_shadow = true;
    RpcServer server(2, options);
    tinyrpc::metrics::Registry registry;
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, BufferView request) {
                                          return Expected<Buffer>(echo(request));
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();
    {
        std::vector<std::unique_ptr<RpcChannel>> channels;
        ASSERT_TRUE(call_echo_in_turn(server, 4, channels));
        EXPECT_EQ(server.accepted_count(0), 2U);
        EXPECT_EQ(server.accepted_count(1), 2U);
        EXPECT_EQ(server.accept_comparisons(), 4U);
        EXPECT_EQ(server.accept_divergences(), 0U);

        server.publish_metrics(registry);
        const std::string rendered = registry.render();
        EXPECT_NE(rendered.find("tinyrpc_server_accept_mode{mode=\"weighted\"}"), std::string::npos)
            << rendered;
    }
    server.stop();
}

// The reply path: an in-place handler encodes into the connection's scratch, and that
// scratch is handed back for the next request with its capacity intact.
TEST(InPlaceServiceTest, ReusesTheConnectionScratchBetweenRequests) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);

    struct Observation {
        const std::uint8_t* data = nullptr;
        std::size_t capacity = 0;
    };
    std::vector<Observation> seen;
    const auto registered = server.register_in_place_service(
        "Encode", [&seen](std::string_view method, BufferView request, Buffer& out) {
            EXPECT_EQ(method, "Encode");
            if (out.size() != 0) {
                return Expected<void>(ErrorCode::INVALID_ARGUMENT);
            }
            seen.push_back(Observation{out.data(), out.capacity()});
            out.append(std::string_view("pong:"));
            out.append(request);
            return tinyrpc::make_ok();
        });
    ASSERT_TRUE(registered.has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    std::vector<std::string> replies;
    std::vector<std::string> errors;
    {
        RpcChannel channel("127.0.0.1", server.port(), 2000);
        const auto invoke = [&channel, &replies, &errors](std::string_view text) {
            Buffer request;
            request.append(text);
            const Expected<Buffer> response = channel.call("Encode", "Encode", request.view());
            if (!response) {
                errors.emplace_back(tinyrpc::to_string(response.error()));
                return;
            }
            replies.push_back(response.value().to_string());
        };
        invoke("ping");
        invoke("ping-again");
        invoke("ping-again");
    }

    reactor.stop();
    loop.join();
    server.stop();

    ASSERT_TRUE(errors.empty()) << errors.front();
    ASSERT_EQ(replies.size(), 3U);
    EXPECT_EQ(replies[0], "pong:ping");
    EXPECT_EQ(replies[1], "pong:ping-again");
    EXPECT_EQ(replies[2], "pong:ping-again");
    ASSERT_EQ(seen.size(), 3U);
    // The first request meets an empty buffer and allocates; the two after it find the
    // capacity the first reply asked for, and the same storage, so they do not allocate.
    EXPECT_EQ(seen[0].capacity, 0U);
    EXPECT_GT(seen[1].capacity, 0U);
    EXPECT_EQ(seen[1].data, seen[2].data);
    EXPECT_EQ(seen[1].capacity, seen[2].capacity);
}

TEST(InPlaceServiceTest, RejectsAnEmptyHandler) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    EXPECT_FALSE(
        server.register_in_place_service("Empty", RpcServer::InPlaceHandler{}).has_value());
}

TEST(InPlaceServiceTest, AnInPlaceHandlerBehindAChainStillAnswers) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext&, const tinyrpc::rpc::Next& next) { return next(); });
    RpcServer server(reactor, options);
    ASSERT_TRUE(
        server
            .register_in_place_service("Encode",
                                       [](std::string_view, BufferView request, Buffer& out) {
                                           out.append(std::string_view("chained:"));
                                           out.append(request);
                                           return tinyrpc::make_ok();
                                       })
            .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    std::string reply;
    std::string error;
    {
        RpcChannel channel("127.0.0.1", server.port(), 2000);
        Buffer request;
        request.append(std::string_view("ping"));
        const Expected<Buffer> response = channel.call("Encode", "Encode", request.view());
        if (!response) {
            error = tinyrpc::to_string(response.error());
        } else {
            reply = response.value().to_string();
        }
    }

    reactor.stop();
    loop.join();
    server.stop();

    ASSERT_TRUE(error.empty()) << error;
    EXPECT_EQ(reply, "chained:ping");
}

TEST(InPlaceServiceTest, ThrowingInPlaceHandlerRepliesInternalError) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(
        server
            .register_in_place_service("Encode",
                                       [](std::string_view, BufferView, Buffer&) -> Expected<void> {
                                           throw std::runtime_error("in-place boom");
                                       })
            .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const Expected<Buffer> failed = channel.call("Encode", "Encode", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server.failure_count(), 1U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(InPlaceServiceTest, ThrowingChainedInPlaceHandlerRepliesInternalError) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext&, const tinyrpc::rpc::Next& next) { return next(); });
    RpcServer server(reactor, options);
    ASSERT_TRUE(
        server
            .register_in_place_service("Encode",
                                       [](std::string_view, BufferView, Buffer&) -> Expected<void> {
                                           throw std::runtime_error("chained in-place boom");
                                       })
            .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const Expected<Buffer> failed = channel.call("Encode", "Encode", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server.failure_count(), 1U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    reactor.stop();
    loop.join();
    server.stop();
}

}  // namespace
