#include "tinyrpc/rpc/rpc_server.hpp"
#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/peer_limit.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/trace/sampler.hpp"
#include "tinyrpc/trace/span.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "collecting_exporter.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

// The audit sink can run on a worker as well as the reactor thread, so the capture needs
// its own lock: tests read it after the calls being audited have returned.
struct AuditCapture {
    std::mutex mutex;
    std::vector<tinyrpc::rpc::AuditRecord> records;

    std::vector<tinyrpc::rpc::AuditRecord> snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return records;
    }
};

class RpcServerTest : public ::testing::Test {
protected:
    void SetUp() override {
        const Expected<void> echo = server_.register_service(
            "Echo", [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(std::string_view("pong:"));
                response.append(request);
                return response;
            });
        ASSERT_TRUE(echo.has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(RpcServerTest, CallsEchoOverFrames) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:ping");
    EXPECT_EQ(server_.request_count(), 1U);
    EXPECT_TRUE(channel.connected());
}

TEST_F(RpcServerTest, PublishesCountersToMetricsRegistry) {
    tinyrpc::metrics::Registry registry;
    server_.set_metrics(&registry);
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value());
    const auto missing = channel.call("Echo", "Missing", request.view());
    ASSERT_FALSE(missing.has_value());
    (void)channel.call("Missing", "Echo", request.view());

    const std::string endpoint = "127.0.0.1:" + std::to_string(server_.port());
    const std::string rendered = registry.render();
    EXPECT_NE(rendered.find("tinyrpc_rpc_requests_total{endpoint=\"" + endpoint + "\"} 3"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_failures_total{endpoint=\"" + endpoint + "\"} 2"),
              std::string::npos);

    // Per (service, method) series, one status counter per outcome, and a
    // handler latency histogram that observed exactly the three calls.
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_method_requests_total{method=\"Echo\",service=\"Echo\"} 1"),
        std::string::npos);
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_method_requests_total{method=\"Missing\",service=\"Echo\"} 1"),
        std::string::npos);
    // Every request counter slices by listening endpoint, so two servers in one
    // process can be told apart after a scrape is aggregated.
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint + "\",status=\"ok\"} 1"),
        std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint +
                            "\",status=\"method_not_found\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_status_total{endpoint=\"" + endpoint +
                            "\",status=\"service_not_found\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_handler_seconds histogram"), std::string::npos);
    EXPECT_NE(
        rendered.find("tinyrpc_rpc_handler_seconds_count{method=\"Echo\",service=\"Echo\"} 1"),
        std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_handler_seconds_bucket{method=\"Echo\",service=\"Echo\","
                            "le=\"+Inf\"} 1"),
              std::string::npos);

    // Per endpoint latency without the method label: two calls reached a handler
    // (Echo/Echo and Echo/Missing), the third never found the service.
    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_endpoint_handler_seconds histogram"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_endpoint_handler_seconds_count{endpoint=\"" + endpoint +
                            "\"} 2"),
              std::string::npos);

    // A peer controlled service name never becomes a label value, so junk
    // requests cannot grow the registry.
    EXPECT_EQ(rendered.find("service=\"Missing\""), std::string::npos);

    server_.publish_metrics(registry);
    const std::string gauges = registry.render();
    EXPECT_NE(gauges.find("tinyrpc_server_reactors 1"), std::string::npos);
    EXPECT_NE(gauges.find("tinyrpc_server_services 1"), std::string::npos);
    EXPECT_NE(
        gauges.find("tinyrpc_server_endpoint_active_connections{endpoint=\"" + endpoint + "\"}"),
        std::string::npos);
}

TEST_F(RpcServerTest, ReportsUnknownMethod) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const Buffer request;
    const auto response = channel.call("Echo", "Missing", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::METHOD_NOT_FOUND);
    EXPECT_EQ(server_.failure_count(), 1U);
}

TEST_F(RpcServerTest, ReportsUnknownService) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const Buffer request;
    const auto response = channel.call("Missing", "Echo", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(RpcServerTest, RejectsDuplicateAndInvalidRegistrations) {
    const auto duplicate = server_.register_service(
        "Echo", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error(), ErrorCode::ALREADY_EXISTS);

    const auto empty_name = server_.register_service(
        "", [](std::string_view, tinyrpc::BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_FALSE(empty_name.has_value());
    EXPECT_EQ(empty_name.error(), ErrorCode::INVALID_ARGUMENT);

    const auto empty_handler = server_.register_service("Broken", RpcServer::Handler{});
    ASSERT_FALSE(empty_handler.has_value());
    EXPECT_EQ(empty_handler.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(RpcServerTest, ReconnectsAfterChannelClose) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("a"));
    ASSERT_TRUE(channel.call("Echo", "Echo", request.view()).has_value());
    channel.close();
    EXPECT_FALSE(channel.connected());

    Buffer request_again;
    request_again.append(std::string_view("b"));
    const auto response = channel.call("Echo", "Echo", request_again.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "pong:b");
    EXPECT_EQ(server_.request_count(), 2U);
}

// A payload that spans more than one read chunk: the connection buffer has to
// keep growing once it is full, and the response comes back in one piece.
TEST_F(RpcServerTest, EchoesAPayloadLargerThanTheReadChunk) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const std::string payload(3 * tinyrpc::CONNECTION_READ_BUFFER_SIZE, 'x');
    Buffer request;
    request.append(std::string_view(payload));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().size(), payload.size() + 5U);
    EXPECT_EQ(response.value().view().first(5).as_string_view(), "pong:");
}

// The reactors of an owned pool share one listener, so they report the same
// endpoint label, and the series they resolve is the one for the bound port.
TEST_F(RpcServerTest, ThrowingSyncHandlerRepliesInternalError) {
    ASSERT_TRUE(server_
                    .register_service("Boom",
                                      [](std::string_view, BufferView) -> Expected<Buffer> {
                                          throw std::runtime_error("sync handler boom");
                                      })
                    .has_value());

    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto failed = channel.call("Boom", "Boom", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server_.failure_count(), 1U);
    EXPECT_EQ(server_.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    const auto served = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "pong:ping");
    EXPECT_EQ(server_.inflight_requests(), 0U);
}

TEST(RpcServerOwnedPoolTest, LabelsReactorPoolWithTheBoundEndpoint) {
    auto echo = [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
        if (method != "Echo") {
            return ErrorCode::METHOD_NOT_FOUND;
        }
        Buffer response;
        response.append(request);
        return response;
    };
    RpcServer server(2);
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    tinyrpc::metrics::Registry registry;
    server.set_metrics(&registry);
    {
        RpcChannel channel("127.0.0.1", server.port(), 2000);
        Buffer request;
        request.append(std::string_view("ping"));
        const auto response = channel.call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    }

    const std::string endpoint = "127.0.0.1:" + std::to_string(server.port());
    const std::string rendered = registry.render();
    const std::string series = "tinyrpc_rpc_requests_total{endpoint=\"" + endpoint + "\"} 1";
    ASSERT_NE(rendered.find(series), std::string::npos);
    // One series, not one per reactor: the label is the listener, not the thread.
    const std::size_t first = rendered.find("tinyrpc_rpc_requests_total{");
    EXPECT_EQ(rendered.find("tinyrpc_rpc_requests_total{", first + 1), std::string::npos);
    server.stop();
}

// Async services run on the worker pool and answer through the request context.
// The reactor keeps accepting and decoding while a handler is busy.
class RpcServerAsyncTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, options);
        ASSERT_TRUE(reactor_.open().has_value());
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    void run() {
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

bool read_frame(int fd, Buffer& incoming, tinyrpc::codec::FrameHeader& header,
                std::string& payload);
bool read_frame(int fd, tinyrpc::codec::FrameHeader& header, std::string& payload);
Buffer encode_request_with_deadline(const char* service, std::uint64_t request_id,
                                    std::uint64_t deadline_unix_ms);
std::uint64_t now_unix_ms();

// A cancel names a request the caller stopped waiting for, and the worker sees it at its
// next checkpoint. The frame comes from a raw peer rather than from the channel, because
// a channel giving up and a server enforcing the same deadline fire at the same instant:
// this way the cancel is the only thing that can end the call early.
TEST_F(RpcServerAsyncTest, TellsTheWorkerThatTheCallerCancelled) {
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto cancelled_seen = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Slow",
                        [started, cancelled_seen, finished](RpcServer::RequestContext context,
                                                            Buffer request) {
                            (void)request;
                            started->store(true, std::memory_order_release);
                            for (int attempt = 0; attempt < 8000 && !context.cancelled();
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            cancelled_seen->store(context.cancelled());
                            finished->store(true, std::memory_order_release);
                            context.reply(Buffer{});
                        })
                    .has_value());
    ASSERT_TRUE(server_
                    ->register_async_service("Fast",
                                             [](RpcServer::RequestContext context, Buffer request) {
                                                 (void)request;
                                                 Buffer response;
                                                 response.append(std::string_view("done"));
                                                 context.reply(std::move(response));
                                             })
                    .has_value());
    run();

    const auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());

    // No metadata block, so no deadline: the server has nothing to answer before the
    // handler does, and the cancel is what ends the call early.
    const auto encode_request = [](const char* service, std::uint64_t request_id,
                                   const char* body) {
        tinyrpc::codec::FrameHeader header;
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = request_id;
        Buffer encoded;
        const auto framed = tinyrpc::codec::encode_frame(
            header, BufferView(service), BufferView("Work"), BufferView(body), encoded);
        (void)framed;
        return encoded;
    };

    const Buffer request = encode_request("Slow", 700, "work");
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));

    tinyrpc::codec::FrameHeader cancel_header;
    cancel_header.type = tinyrpc::codec::MessageType::STREAM_CANCEL;
    cancel_header.request_id = 700;
    Buffer cancel;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(cancel_header, BufferView{}, BufferView{},
                                             BufferView{}, cancel)
                    .has_value());
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), cancel.data(), cancel.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(cancel.size()));

    for (int attempt = 0; attempt < 8000 && !finished->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(finished->load(std::memory_order_acquire));
    EXPECT_TRUE(cancelled_seen->load(std::memory_order_acquire));

    // The connection is still usable: the next request on the same socket is served, and
    // whatever the cancelled handler produced is gone rather than mistaken for its answer.
    const Buffer next = encode_request("Fast", 701, "after");
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), next.data(), next.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(next.size()));
    tinyrpc::codec::FrameHeader reply_header;
    std::string payload;
    bool served = false;
    Buffer rest;
    for (int attempt = 0; attempt < 2 && !served; ++attempt) {
        if (!read_frame(peer->get(), rest, reply_header, payload)) {
            break;
        }
        served = reply_header.request_id == 701;
    }
    EXPECT_TRUE(served);
    EXPECT_EQ(payload, "done");
}

// A saturated pool refuses the third task before it reaches a handler. The
// deadline timer armed for that task must be cancelled, the reply gate closed,
// and only one OVERLOADED frame may leave the server.
TEST_F(RpcServerAsyncTest, RejectedTaskCancelsDeadlineAndRepliesOverloadedOnce) {
    RpcServer::Options options;
    options.worker_count = 1;
    options.workers.queue_capacity = 1;
    RpcServer server(1, std::move(options));

    auto started = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server
                    .register_async_service(
                        "Blocker",
                        [started, release](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            for (int attempt = 0;
                                 attempt < 10000 && !release->load(std::memory_order_acquire);
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            Buffer response;
                            response.append(std::string_view("blocked"));
                            context.reply(std::move(response));
                        })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    // The queue rounds its capacity up to a floor of 64 slots, and one connection
    // may only have that many requests outstanding, so filling the pool takes two
    // peers: the first fills every slot but one, the second takes the last slot.
    constexpr std::size_t kQueueSlots = 64;
    constexpr std::uint64_t kFirstRequestId = 601;
    constexpr std::uint64_t kSecondPeerRequestId = 700;
    constexpr std::uint64_t kRejectedRequestId = 603;

    const auto encode_request = [](std::uint64_t request_id, Buffer& out) {
        tinyrpc::codec::FrameHeader header;
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = request_id;
        (void)tinyrpc::codec::encode_frame(header, BufferView("Blocker"), BufferView("Echo"),
                                           BufferView("hello"), out);
    };
    const auto send_request = [](int fd, const Buffer& encoded) {
        return tinyrpc::test::send_bytes(fd, encoded.data(), encoded.size(),
                                         tinyrpc::SEND_NO_SIGNAL_FLAGS) ==
               static_cast<ssize_t>(encoded.size());
    };
    const auto wait_for_pending = [&server](std::size_t expected) {
        tinyrpc::ThreadPool* pool = server.workers_for("Blocker");
        for (int attempt = 0; attempt < 5000; ++attempt) {
            if (pool != nullptr && pool->pending_count() == expected) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };

    auto first = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(first.has_value());
    Buffer encoded;
    encode_request(kFirstRequestId, encoded);
    ASSERT_TRUE(send_request(first->get(), encoded));
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));
    for (std::uint64_t request_id = kFirstRequestId + 1; request_id < kFirstRequestId + kQueueSlots;
         ++request_id) {
        Buffer queued;
        encode_request(request_id, queued);
        ASSERT_TRUE(send_request(first->get(), queued));
    }
    ASSERT_TRUE(wait_for_pending(kQueueSlots - 1));

    auto second = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(second.has_value());
    Buffer last_slot;
    encode_request(kSecondPeerRequestId, last_slot);
    ASSERT_TRUE(send_request(second->get(), last_slot));
    ASSERT_TRUE(wait_for_pending(kQueueSlots));

    // The queue is now full, so this frame never reaches the handler: its armed
    // deadline timer must be cancelled and the refusal must be the only frame.
    tinyrpc::codec::FrameHeader rejected_header;
    rejected_header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    rejected_header.request_id = kRejectedRequestId;
    tinyrpc::codec::FrameMetadata rejected_metadata;
    rejected_metadata.deadline_unix_ms = now_unix_ms() + 300;
    Buffer rejected;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(rejected_header, rejected_metadata,
                                             BufferView("Blocker"), BufferView("Echo"),
                                             BufferView("hello"), rejected)
                    .has_value());
    ASSERT_TRUE(send_request(second->get(), rejected));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(second->get(), header, payload));
    EXPECT_EQ(header.request_id, kRejectedRequestId);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::RESOURCE_EXHAUSTED);
    EXPECT_EQ(server.failure_count(), 1U);

    // Past the deadline that was armed before the refusal: a leaked timer would
    // settle this request a second time, either as another frame or as an
    // inflight underflow.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    std::uint8_t extra[64];
    EXPECT_LE(tinyrpc::test::recv_bytes(second->get(), extra, sizeof(extra), 0), 0);
    EXPECT_EQ(server.failure_count(), 1U);

    release->store(true, std::memory_order_release);
    bool drained = false;
    for (int attempt = 0; attempt < 8000 && !drained; ++attempt) {
        drained = server.inflight_requests() == 0U;
        if (!drained) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_TRUE(drained);
    EXPECT_EQ(server.failure_count(), 1U);

    Buffer rest;
    EXPECT_TRUE(read_frame(second->get(), rest, header, payload));
    EXPECT_EQ(header.request_id, kSecondPeerRequestId);
    EXPECT_EQ(payload, "blocked");

    first->reset();
    second->reset();
    server.stop();
}

// A cancel retires the async call on the reactor: the reply gate closes, the
// deadline timer disappears, and a handler that answers late stays silent.
TEST_F(RpcServerAsyncTest, CancelRetiresAsyncRequestAndLateReplyIsSilent) {
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Slow",
                        [started, finished](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            for (int attempt = 0; attempt < 8000 && !context.cancelled();
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            context.reply(Buffer{});
                            finished->store(true, std::memory_order_release);
                        })
                    .has_value());
    run();

    auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 710, now_unix_ms() + 5000);
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));
    EXPECT_EQ(server_->inflight_requests(), 1U);

    tinyrpc::codec::FrameHeader cancel_header;
    cancel_header.type = tinyrpc::codec::MessageType::STREAM_CANCEL;
    cancel_header.request_id = 710;
    Buffer cancel;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(cancel_header, BufferView{}, BufferView{},
                                             BufferView{}, cancel)
                    .has_value());
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), cancel.data(), cancel.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(cancel.size()));

    bool retired = false;
    for (int attempt = 0; attempt < 8000 && !retired; ++attempt) {
        retired = server_->inflight_requests() == 0U;
        if (!retired) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_TRUE(retired);
    for (int attempt = 0; attempt < 8000 && !finished->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(finished->load(std::memory_order_acquire));
    EXPECT_EQ(server_->inflight_requests(), 0U);
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 1U);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::uint8_t extra[64];
    EXPECT_LE(tinyrpc::test::recv_bytes(peer->get(), extra, sizeof(extra), 0), 0);
    peer->reset();
}

// Closing the socket retires every async unary call still attached to it. The
// armed deadline timer is cancelled, so the request is settled exactly once.
TEST_F(RpcServerAsyncTest, ConnectionCloseRetiresAsyncRequestAndCancelsDeadline) {
    RpcServer::Options options;
    options.worker_count = 1;
    options.connections.idle_sweep_interval_ms = 10;
    server_.reset();
    server_ = std::make_unique<RpcServer>(reactor_, options);

    auto started = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Slow",
                        [started, release, finished](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            for (int attempt = 0;
                                 attempt < 5000 && !release->load(std::memory_order_acquire);
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            context.reply(Buffer{});
                            finished->store(true, std::memory_order_release);
                        })
                    .has_value());
    run();

    auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 720, now_unix_ms() + 300);
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));
    EXPECT_EQ(server_->inflight_requests(), 1U);

    peer->reset();
    bool retired = false;
    for (int attempt = 0; attempt < 2000 && !retired; ++attempt) {
        retired = server_->inflight_requests() == 0U;
        if (!retired) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_TRUE(retired);
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 1U);

    // Past the deadline: a leaked timer would settle the request a second time.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    EXPECT_EQ(server_->inflight_requests(), 0U);
    EXPECT_EQ(server_->failure_count(), 1U);

    release->store(true, std::memory_order_release);
    for (int attempt = 0; attempt < 5000 && !finished->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(finished->load(std::memory_order_acquire));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(server_->inflight_requests(), 0U);
    EXPECT_EQ(server_->failure_count(), 1U);
}

// After the grace period, shutdown retires remaining async calls instead of
// leaving their timers and inflight entries behind.
TEST_F(RpcServerAsyncTest, ShutdownCancelsArmedAsyncTimers) {
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);
    auto finished = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Slow",
                        [started, release, finished](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            for (int attempt = 0;
                                 attempt < 5000 && !release->load(std::memory_order_acquire);
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            context.reply(Buffer{});
                            finished->store(true, std::memory_order_release);
                        })
                    .has_value());
    run();

    auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 730, now_unix_ms() + 300);
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));
    EXPECT_EQ(server_->inflight_requests(), 1U);

    server_->shutdown(std::chrono::milliseconds(20));
    EXPECT_EQ(server_->inflight_requests(), 0U);
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 1U);

    // Past the deadline: a leaked timer would answer after shutdown returned.
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    std::uint8_t extra[64];
    EXPECT_LE(tinyrpc::test::recv_bytes(peer->get(), extra, sizeof(extra), 0), 0);

    release->store(true, std::memory_order_release);
    for (int attempt = 0; attempt < 5000 && !finished->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(finished->load(std::memory_order_acquire));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(server_->inflight_requests(), 0U);
    EXPECT_EQ(server_->failure_count(), 1U);
    peer->reset();
}

TEST_F(RpcServerAsyncTest, AnswersFromAWorkerThread) {
    std::atomic<bool> ran_off_the_calling_thread{false};
    const auto loop_thread = std::this_thread::get_id();
    const Expected<void> registered = server_->register_async_service(
        "Echo", [&ran_off_the_calling_thread, loop_thread](RpcServer::RequestContext context,
                                                           Buffer request) {
            ran_off_the_calling_thread.store(std::this_thread::get_id() != loop_thread,
                                             std::memory_order_relaxed);
            Buffer response;
            response.append(std::string_view("async:"));
            response.append(request.view());
            response.append(std::string_view(":"));
            response.append(context.method());
            context.reply(std::move(response));
        });
    ASSERT_TRUE(registered.has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Ping", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), "async:hello:Ping");
    EXPECT_TRUE(ran_off_the_calling_thread.load(std::memory_order_relaxed));
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 0U);
    // The counter is decremented on the reactor thread after the frame is
    // written, so the caller can read its reply before the window closes. Wait
    // for it instead of depending on which side wins that race.
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(server_->inflight_requests(), 0U);
}

// A handler that answers from both its success and its error path must not put
// two frames on the wire for one request, otherwise the next call on the same
// connection reads a reply that belongs to the previous one.
TEST_F(RpcServerAsyncTest, IgnoresASecondReply) {
    // Shared rather than a local: the handler runs on a worker and can still be walking
    // its body after this function returns, and a reference to a dead stack frame is the
    // kind of bug a release build hides.
    const auto replies = std::make_shared<std::atomic<int>>(0);
    ASSERT_TRUE(server_
                    ->register_async_service("Twice",
                                             [replies](RpcServer::RequestContext context, Buffer) {
                                                 Buffer first;
                                                 first.append(std::string_view("first"));
                                                 context.reply(std::move(first));
                                                 replies->fetch_add(1, std::memory_order_relaxed);
                                                 Buffer second;
                                                 second.append(std::string_view("second"));
                                                 context.reply(std::move(second));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto first = channel.call("Twice", "Any", request.view());
    ASSERT_TRUE(first.has_value()) << std::string(tinyrpc::to_string(first.error()));
    EXPECT_EQ(first.value().to_string(), "first");
    // reply() only posts the answer to the reactor, so the client can be served
    // before the handler has walked on to this counter. Wait for it with a bound
    // instead of assuming the handler thread is ahead of the socket; the second
    // reply is dropped by the reply-once gate and never adds to the count.
    for (int spin = 0; spin < 2000 && replies->load(std::memory_order_relaxed) == 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(replies->load(std::memory_order_relaxed), 1);

    const auto second = channel.call("Twice", "Any", request.view());
    ASSERT_TRUE(second.has_value()) << std::string(tinyrpc::to_string(second.error()));
    EXPECT_EQ(second.value().to_string(), "first");
    EXPECT_EQ(server_->request_count(), 2U);
}

TEST_F(RpcServerAsyncTest, PropagatesHandlerErrors) {
    ASSERT_TRUE(server_
                    ->register_async_service("Broken",
                                             [](RpcServer::RequestContext context, Buffer) {
                                                 context.reply(
                                                     Expected<Buffer>(ErrorCode::INTERNAL_ERROR));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto response = channel.call("Broken", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server_->failure_count(), 1U);
}

TEST_F(RpcServerAsyncTest, ThrowingAsyncHandlerRepliesInternalError) {
    ASSERT_TRUE(server_
                    ->register_async_service("Boom",
                                             [](RpcServer::RequestContext, Buffer) {
                                                 throw std::runtime_error("async handler boom");
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto response = channel.call("Boom", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server_->request_count(), 1U);
    EXPECT_EQ(server_->failure_count(), 1U);
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(server_->inflight_requests(), 0U);
}

TEST_F(RpcServerAsyncTest, UnknownExceptionFromAsyncHandlerRepliesInternalError) {
    ASSERT_TRUE(
        server_->register_async_service("Boom", [](RpcServer::RequestContext, Buffer) { throw 42; })
            .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto response = channel.call("Boom", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server_->failure_count(), 1U);
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(server_->inflight_requests(), 0U);
}

TEST_F(RpcServerAsyncTest, AsyncHandlerReplyThenThrowSendsOneFrame) {
    const auto replied = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service("After",
                                             [replied](RpcServer::RequestContext context, Buffer) {
                                                 Buffer response;
                                                 response.append(std::string_view("first"));
                                                 context.reply(std::move(response));
                                                 replied->store(true, std::memory_order_release);
                                                 throw std::runtime_error("after reply");
                                             })
                    .has_value());
    ASSERT_TRUE(server_
                    ->register_async_service("Follow",
                                             [](RpcServer::RequestContext context, Buffer) {
                                                 Buffer response;
                                                 response.append(std::string_view("second"));
                                                 context.reply(std::move(response));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const Buffer request;
    const auto first = channel.call("After", "Any", request.view());
    ASSERT_TRUE(first.has_value()) << std::string(tinyrpc::to_string(first.error()));
    EXPECT_EQ(first.value().to_string(), "first");
    for (int spin = 0; spin < 2000 && !replied->load(std::memory_order_acquire); ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(replied->load(std::memory_order_acquire));

    const auto second = channel.call("Follow", "Any", request.view());
    ASSERT_TRUE(second.has_value()) << std::string(tinyrpc::to_string(second.error()));
    EXPECT_EQ(second.value().to_string(), "second");
    EXPECT_EQ(server_->request_count(), 2U);
    EXPECT_EQ(server_->failure_count(), 0U);
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(server_->inflight_requests(), 0U);
}

// Graceful shutdown waits for the request that is inside a handler, so the reply
// still leaves through a reactor that has not been torn down yet.
TEST_F(RpcServerAsyncTest, ShutdownWaitsForAnAsyncReply) {
    ASSERT_TRUE(server_
                    ->register_async_service("Slow",
                                             [](RpcServer::RequestContext context, Buffer request) {
                                                 std::this_thread::sleep_for(
                                                     std::chrono::milliseconds(200));
                                                 context.reply(Buffer(request));
                                             })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("late"));
    Expected<Buffer> result = ErrorCode::INTERNAL_ERROR;
    std::thread caller(
        [&channel, &request, &result] { result = channel.call("Slow", "Any", request.view()); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server_->shutdown(std::chrono::milliseconds(3000));
    caller.join();

    ASSERT_TRUE(result.has_value()) << std::string(tinyrpc::to_string(result.error()));
    EXPECT_EQ(result.value().to_string(), "late");
}

// The async path reports two histograms, so a scrape can tell a saturated pool
// (queueing grows) from slow handlers (service time grows).
TEST_F(RpcServerAsyncTest, SplitsQueueingFromHandlerTime) {
    ASSERT_TRUE(
        server_
            ->register_async_service("Echo", [](RpcServer::RequestContext context,
                                                Buffer request) { context.reply(Buffer(request)); })
            .has_value());
    run();

    tinyrpc::metrics::Registry registry;
    server_->set_metrics(&registry);

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Ping", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    // The reply reaches the caller before the completion records its metrics, but
    // the window closes after them, so waiting for it makes the scrape below
    // deterministic.
    for (int spin = 0; spin < 200 && server_->inflight_requests() != 0; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(server_->inflight_requests(), 0U);
    const std::string endpoint = "127.0.0.1:" + std::to_string(server_->port());
    const std::string rendered = registry.render();
    server_->set_metrics(nullptr);
    // Join the reactor before the registry dies: the completion records the
    // sample from that thread, and only the join orders those writes before the
    // destructor of the registry that owns the series.
    reactor_.stop();
    if (loop_.joinable()) {
        loop_.join();
    }

    EXPECT_NE(rendered.find("# TYPE tinyrpc_rpc_queue_seconds histogram"), std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_queue_seconds_count{endpoint=\"" + endpoint + "\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_queue_seconds_bucket{endpoint=\"" + endpoint +
                            "\",le=\"+Inf\"} 1"),
              std::string::npos);
    // Handler time excludes the wait for a worker, and one call is still one
    // sample there.
    EXPECT_NE(rendered.find("tinyrpc_rpc_endpoint_handler_seconds_count{endpoint=\"" + endpoint +
                            "\"} 1"),
              std::string::npos);
}

// The bytes a worker reads are the ones the socket read: the dispatch pins them out
// of the connection's read buffer instead of copying them into a buffer of the task,
// so a large request crosses the thread boundary once.
TEST_F(RpcServerAsyncTest, HandsTheWorkerTheBytesTheSocketRead) {
    auto shared_seen = std::make_shared<std::atomic<bool>>(false);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Echo",
                        [shared_seen](RpcServer::RequestContext context, Buffer request) {
                            shared_seen->store(request.shared(), std::memory_order_release);
                            context.reply(Buffer(request));
                        })
                    .has_value());
    run();

    RpcChannel channel("127.0.0.1", server_->port(), 2000);
    const std::string body(4096, 'x');
    Buffer request;
    request.append(std::string_view(body));
    const auto response = channel.call("Echo", "Ping", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().to_string(), body);
    EXPECT_TRUE(shared_seen->load(std::memory_order_acquire));
}

// Two requests in flight hold two shares of one read buffer at once, so a reply that
// arrives while the other handler still runs must not disturb the bytes of either.
TEST_F(RpcServerAsyncTest, ServesTwoPinnedRequestsOverOneConnection) {
    auto arrived = std::make_shared<std::atomic<int>>(0);
    ASSERT_TRUE(server_
                    ->register_async_service(
                        "Echo",
                        [arrived](RpcServer::RequestContext context, Buffer request) {
                            arrived->fetch_add(1, std::memory_order_acq_rel);
                            // Keep the first request in flight until the second has arrived, so
                            // the read buffer is refilled while a share of it is still out.
                            for (int spin = 0;
                                 spin < 2000 && arrived->load(std::memory_order_acquire) < 2;
                                 ++spin) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            context.reply(Buffer(request));
                        })
                    .has_value());
    run();

    const auto peer = tinyrpc::connect_tcp("127.0.0.1", server_->port());
    ASSERT_TRUE(peer.has_value());
    const std::string first(2048, 'a');
    const std::string second(2048, 'b');
    const auto encode_request = [](std::uint64_t request_id, const std::string& body) {
        tinyrpc::codec::FrameHeader header;
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = request_id;
        Buffer encoded;
        (void)tinyrpc::codec::encode_frame(header, BufferView("Echo"), BufferView("Ping"),
                                           BufferView(body), encoded);
        return encoded;
    };
    Buffer frames;
    frames.append(encode_request(901, first).view());
    frames.append(encode_request(902, second).view());
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), frames.data(), frames.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(frames.size()));

    Buffer incoming;
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    std::string answered_first;
    std::string answered_second;
    for (int frame = 0; frame < 2; ++frame) {
        ASSERT_TRUE(read_frame(peer->get(), incoming, header, payload));
        if (header.request_id == 901) {
            answered_first = payload;
        } else if (header.request_id == 902) {
            answered_second = payload;
        } else {
            FAIL() << "unexpected request id " << header.request_id;
        }
    }
    EXPECT_EQ(answered_first, first);
    EXPECT_EQ(answered_second, second);
}

TEST_F(RpcServerAsyncTest, AuditRecordsRealTerminalOutcome) {
    auto capture = std::make_shared<AuditCapture>();
    auto slow_finished = std::make_shared<std::atomic<bool>>(false);
    RpcServer::Options options;
    options.worker_count = 2;
    options.interceptors.add(
        tinyrpc::rpc::make_audit_interceptor([capture](const tinyrpc::rpc::AuditRecord& record) {
            std::lock_guard<std::mutex> lock(capture->mutex);
            capture->records.push_back(record);
        }));
    RpcServer server(1, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service("Ok", [](RpcServer::RequestContext context,
                                                     Buffer) { context.reply(Buffer{}); })
                    .has_value());
    ASSERT_TRUE(server
                    .register_async_service("Fail",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                context.reply(
                                                    Expected<Buffer>(ErrorCode::INVALID_ARGUMENT));
                                            })
                    .has_value());
    ASSERT_TRUE(server
                    .register_async_service("Boom",
                                            [](RpcServer::RequestContext, Buffer) {
                                                throw std::runtime_error("async audit boom");
                                            })
                    .has_value());
    ASSERT_TRUE(server
                    .register_async_service("Cancel",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                context.reply(
                                                    Expected<Buffer>(ErrorCode::RPC_CANCELLED));
                                            })
                    .has_value());
    ASSERT_TRUE(
        server
            .register_async_service("Slow",
                                    [slow_finished](RpcServer::RequestContext context, Buffer) {
                                        std::this_thread::sleep_for(std::chrono::milliseconds(150));
                                        context.reply(Buffer{});
                                        slow_finished->store(true, std::memory_order_release);
                                    })
            .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    const Buffer request;
    ASSERT_TRUE(channel.call("Ok", "Any", request.view()).has_value());
    const auto failed = channel.call("Fail", "Any", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INVALID_ARGUMENT);
    const auto thrown = channel.call("Boom", "Any", request.view());
    ASSERT_FALSE(thrown.has_value());
    EXPECT_EQ(thrown.error(), ErrorCode::INTERNAL_ERROR);
    const auto cancelled = channel.call("Cancel", "Any", request.view());
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error(), ErrorCode::RPC_CANCELLED);

    auto peer = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(peer.has_value());
    const Buffer timed = encode_request_with_deadline("Slow", 501, now_unix_ms() + 50);
    ASSERT_EQ(tinyrpc::test::send_bytes(peer->get(), timed.data(), timed.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(timed.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(peer->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    peer->reset();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::vector<tinyrpc::rpc::AuditRecord> records;
    while (std::chrono::steady_clock::now() < deadline) {
        records = capture->snapshot();
        if (records.size() >= 5U && slow_finished->load(std::memory_order_acquire)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server.stop();

    ASSERT_EQ(records.size(), 5U);
    auto outcome_of = [&records](const char* service) {
        int count = 0;
        ErrorCode outcome = ErrorCode::OK;
        for (const tinyrpc::rpc::AuditRecord& record : records) {
            if (record.service == service) {
                ++count;
                outcome = record.outcome;
            }
        }
        EXPECT_EQ(count, 1) << service;
        return outcome;
    };
    EXPECT_EQ(outcome_of("Ok"), ErrorCode::OK);
    EXPECT_EQ(outcome_of("Fail"), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(outcome_of("Boom"), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(outcome_of("Cancel"), ErrorCode::RPC_CANCELLED);
    EXPECT_EQ(outcome_of("Slow"), ErrorCode::DEADLINE_EXCEEDED);
}

TEST_F(RpcServerAsyncTest, OuterInterceptorThrowAfterNextSendsOneReply) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto capture = std::make_shared<AuditCapture>();
    auto handled = std::make_shared<std::atomic<int>>(0);
    RpcServer::Options options;
    options.worker_count = 1;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) -> Expected<Buffer> {
            Expected<Buffer> outcome = next();
            if (context.method == "After") {
                throw std::runtime_error("outer async interceptor after next");
            }
            return outcome;
        });
    options.interceptors.add(
        tinyrpc::rpc::make_audit_interceptor([capture](const tinyrpc::rpc::AuditRecord& record) {
            std::lock_guard<std::mutex> lock(capture->mutex);
            capture->records.push_back(record);
        }));
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service("Echo",
                                            [handled](RpcServer::RequestContext context, Buffer) {
                                                handled->fetch_add(1, std::memory_order_relaxed);
                                                Buffer response;
                                                response.append(std::string_view("ok:"));
                                                response.append(context.method());
                                                context.reply(std::move(response));
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto refused = channel.call("Echo", "After", request.view());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(handled->load(std::memory_order_relaxed), 0);
    EXPECT_EQ(server.failure_count(), 1U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    const auto served = channel.call("Echo", "Ok", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "ok:Ok");
    EXPECT_EQ(handled->load(std::memory_order_relaxed), 1);

    const std::vector<tinyrpc::rpc::AuditRecord> records = capture->snapshot();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].method, "After");
    EXPECT_EQ(records[0].outcome, ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(records[1].method, "Ok");
    EXPECT_EQ(records[1].outcome, ErrorCode::OK);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST_F(RpcServerAsyncTest, LimitLinkHoldsSlotUntilAsyncCallFinishes) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto limiter = std::make_shared<tinyrpc::rpc::ConcurrencyLimiter>(1);
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);

    RpcServer::Options options;
    options.worker_count = 2;
    options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(limiter));
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service(
                        "Held",
                        [started, release](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            while (!release->load(std::memory_order_acquire)) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            Buffer response;
                            response.append(std::string_view("done"));
                            context.reply(std::move(response));
                        })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    Buffer request;
    request.append(std::string_view("ping"));
    RpcChannel first_channel("127.0.0.1", server.port(), 3000);
    Expected<Buffer> first_result = ErrorCode::INTERNAL_ERROR;
    std::thread caller([&] { first_result = first_channel.call("Held", "Work", request.view()); });

    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool was_started = started->load(std::memory_order_acquire);
    EXPECT_TRUE(was_started);
    if (was_started) {
        EXPECT_EQ(limiter->in_flight("Held/Work"), 1U);
        RpcChannel second_channel("127.0.0.1", server.port(), 2000);
        const auto refused = second_channel.call("Held", "Work", request.view());
        EXPECT_FALSE(refused.has_value());
        if (!refused) {
            EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
        }
        EXPECT_EQ(limiter->in_flight("Held/Work"), 1U);
    }

    release->store(true, std::memory_order_release);
    caller.join();
    ASSERT_TRUE(first_result.has_value()) << std::string(tinyrpc::to_string(first_result.error()));
    EXPECT_EQ(first_result.value().to_string(), "done");
    EXPECT_EQ(limiter->in_flight("Held/Work"), 0U);

    RpcChannel third_channel("127.0.0.1", server.port(), 2000);
    const auto served = third_channel.call("Held", "Work", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "done");
    EXPECT_EQ(limiter->in_flight("Held/Work"), 0U);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST_F(RpcServerAsyncTest, LimitLinkReleasesSlotOnThrowDeadlineAndCancel) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto limiter = std::make_shared<tinyrpc::rpc::ConcurrencyLimiter>(1);
    auto slow_finished = std::make_shared<std::atomic<bool>>(false);
    auto cancel_started = std::make_shared<std::atomic<bool>>(false);
    auto cancel_seen = std::make_shared<std::atomic<bool>>(false);
    auto cancel_finished = std::make_shared<std::atomic<bool>>(false);

    RpcServer::Options options;
    options.worker_count = 2;
    options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(limiter));
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service("Throw",
                                            [](RpcServer::RequestContext, Buffer) {
                                                throw std::runtime_error("async limit throw");
                                            })
                    .has_value());
    ASSERT_TRUE(
        server
            .register_async_service("Slow",
                                    [slow_finished](RpcServer::RequestContext context, Buffer) {
                                        std::this_thread::sleep_for(std::chrono::milliseconds(150));
                                        context.reply(Buffer{});
                                        slow_finished->store(true, std::memory_order_release);
                                    })
            .has_value());
    ASSERT_TRUE(server
                    .register_async_service(
                        "Cancel",
                        [cancel_started, cancel_seen, cancel_finished](
                            RpcServer::RequestContext context, Buffer) {
                            cancel_started->store(true, std::memory_order_release);
                            for (int attempt = 0; attempt < 8000 && !context.cancelled();
                                 ++attempt) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            cancel_seen->store(context.cancelled(), std::memory_order_release);
                            context.reply(Buffer{});
                            cancel_finished->store(true, std::memory_order_release);
                        })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto thrown = channel.call("Throw", "Any", request.view());
    ASSERT_FALSE(thrown.has_value());
    EXPECT_EQ(thrown.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(limiter->in_flight("Throw/Any"), 0U);

    const auto deadline_peer = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(deadline_peer.has_value());
    const Buffer expired_slow = encode_request_with_deadline("Slow", 502, now_unix_ms() + 50);
    ASSERT_EQ(tinyrpc::test::send_bytes(deadline_peer->get(), expired_slow.data(),
                                        expired_slow.size(), tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(expired_slow.size()));
    tinyrpc::codec::FrameHeader deadline_header;
    std::string deadline_payload;
    ASSERT_TRUE(read_frame(deadline_peer->get(), deadline_header, deadline_payload));
    EXPECT_EQ(deadline_header.request_id, 502U);
    EXPECT_EQ(deadline_header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(limiter->in_flight("Slow/Echo"), 0U);
    for (int attempt = 0; attempt < 2000 && !slow_finished->load(std::memory_order_acquire);
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(slow_finished->load(std::memory_order_acquire));
    EXPECT_EQ(limiter->in_flight("Slow/Echo"), 0U);

    const auto cancel_peer = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(cancel_peer.has_value());
    tinyrpc::codec::FrameHeader cancel_request_header;
    cancel_request_header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    cancel_request_header.request_id = 503;
    Buffer cancel_request;
    (void)tinyrpc::codec::encode_frame(cancel_request_header, BufferView("Cancel"),
                                       BufferView("Work"), BufferView("body"), cancel_request);
    ASSERT_EQ(tinyrpc::test::send_bytes(cancel_peer->get(), cancel_request.data(),
                                        cancel_request.size(), tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(cancel_request.size()));
    for (int attempt = 0; attempt < 5000 && !cancel_started->load(std::memory_order_acquire);
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(cancel_started->load(std::memory_order_acquire));
    EXPECT_EQ(limiter->in_flight("Cancel/Work"), 1U);

    tinyrpc::codec::FrameHeader cancel_header;
    cancel_header.type = tinyrpc::codec::MessageType::STREAM_CANCEL;
    cancel_header.request_id = 503;
    Buffer cancel;
    ASSERT_TRUE(tinyrpc::codec::encode_frame(cancel_header, BufferView{}, BufferView{},
                                             BufferView{}, cancel)
                    .has_value());
    ASSERT_EQ(tinyrpc::test::send_bytes(cancel_peer->get(), cancel.data(), cancel.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(cancel.size()));
    for (int attempt = 0; attempt < 8000 && !cancel_finished->load(std::memory_order_acquire);
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(cancel_finished->load(std::memory_order_acquire));
    EXPECT_TRUE(cancel_seen->load(std::memory_order_acquire));
    EXPECT_EQ(limiter->in_flight("Cancel/Work"), 0U);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerAsyncRegistrationTest, RequiresWorkerThreads) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    const auto registered = server.register_async_service(
        "Echo", [](RpcServer::RequestContext context, Buffer) { context.reply(Buffer{}); });
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error(), ErrorCode::INVALID_ARGUMENT);

    const auto empty_handler = server.register_async_service("Echo", RpcServer::AsyncHandler{});
    ASSERT_FALSE(empty_handler.has_value());
    EXPECT_EQ(empty_handler.error(), ErrorCode::INVALID_ARGUMENT);
}

// Reads one complete frame off a non blocking client socket, or gives up. A
// socket with nothing pending reports a short read, so the loop retries until
// the deadline instead of distinguishing errno values.
bool read_frame(int fd, tinyrpc::codec::FrameHeader& header, std::string& payload) {
    Buffer incoming;
    return read_frame(fd, incoming, header, payload);
}

// The variant that owns the buffer across calls. Two answers can share one segment,
// so the bytes a read brought in beyond the frame it returns belong to the next
// frame; the frame that is returned is consumed from that buffer, which is what
// makes a second call see the second answer instead of the first one again.
bool read_frame(int fd, Buffer& incoming, tinyrpc::codec::FrameHeader& header,
                std::string& payload) {
    std::uint8_t chunk[1024];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            header = decoded->header;
            payload = std::string(decoded->payload.as_string_view());
            incoming.consume(decoded->header.frame_size);
            return true;
        }
        if (decoded.error() != ErrorCode::TRUNCATED) {
            return false;
        }
        const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
        if (received > 0) {
            incoming.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// A PING as this build writes it: the range plus the feature bits, zero unless a case is
// exercising them.
Buffer encode_ping(std::uint64_t request_id, tinyrpc::codec::ProtocolVersionRange range,
                   std::uint32_t features = 0) {
    tinyrpc::codec::Negotiation negotiation;
    negotiation.range = range;
    negotiation.features = features;
    std::uint8_t payload[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_negotiation(negotiation, payload);
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::PING;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(header, BufferView{}, BufferView{},
                                                     BufferView(payload, sizeof(payload)), encoded);
    (void)result;
    return encoded;
}

// One unary request carrying the metadata block a version 2 caller sends, so the
// server's deadline handling runs over a real socket instead of on a hand built
// frame.
Buffer encode_request_with_deadline(const char* service, std::uint64_t request_id,
                                    std::uint64_t deadline_unix_ms) {
    tinyrpc::codec::FrameMetadata metadata;
    metadata.deadline_unix_ms = deadline_unix_ms;
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(
        header, metadata, BufferView(service), BufferView("Echo"), BufferView("hello"), encoded);
    (void)result;
    return encoded;
}

std::uint64_t now_unix_ms() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

// A PING is answered on the reactor thread before any routing happens, so a
// client can learn the server's protocol range without touching the request
// path or the request metrics.
TEST(RpcServerPingTest, AnswersWithItsOwnRange) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer ping = encode_ping(7, {1, 1});
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), ping.data(), ping.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(ping.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 7U);

    const auto remote = tinyrpc::codec::decode_negotiation(BufferView(payload));
    ASSERT_TRUE(remote.has_value()) << std::string(tinyrpc::to_string(remote.error()));
    EXPECT_EQ(remote->range.min, tinyrpc::RPC_PROTOCOL_VERSION_MIN);
    EXPECT_EQ(remote->range.max, tinyrpc::RPC_PROTOCOL_VERSION_MAX);
    // Nothing installed on this server, so it adds no compressor; the stream window is part
    // of the protocol this build always speaks, so it is there whether or not anything else
    // is.
    EXPECT_EQ(remote->features, tinyrpc::RPC_FEATURE_STREAM_WINDOW);
    // A PING is not a request: it must not move the request counters.
    EXPECT_EQ(server.request_count(), 0U);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// A peer that speaks no common version still gets an answer, so it can report
// what the server supports instead of guessing at a closed socket.
TEST(RpcServerPingTest, RejectsAnIncompatibleRange) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    // Above the server's range, derived from the constants so that raising the
    // supported range cannot silently turn this into an overlapping offer.
    const auto above = static_cast<std::uint16_t>(tinyrpc::RPC_PROTOCOL_VERSION_MAX + 1);
    const Buffer ping = encode_ping(11, {above, static_cast<std::uint16_t>(above + 1)});
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), ping.data(), ping.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(ping.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::NOT_SUPPORTED);
    EXPECT_EQ(header.request_id, 11U);

    const auto remote = tinyrpc::codec::decode_negotiation(BufferView(payload));
    ASSERT_TRUE(remote.has_value()) << std::string(tinyrpc::to_string(remote.error()));
    EXPECT_EQ(remote->range.max, tinyrpc::RPC_PROTOCOL_VERSION_MAX);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The channel negotiates once per connection, before the first request, and
// exposes the result.
TEST(RpcServerPingTest, ChannelNegotiatesOnTheFirstCall) {
    RpcServer server(2);
    const auto echo = [](std::string_view, BufferView request) -> Expected<Buffer> {
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    EXPECT_FALSE(channel.negotiated_version().has_value());

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->to_string(), "hello");

    EXPECT_EQ(channel.negotiated_version(), tinyrpc::RPC_PROTOCOL_VERSION_MAX);
    // The negotiation frame is not a request.
    EXPECT_EQ(server.request_count(), 1U);

    server.stop();
}

// A request whose deadline already passed is answered without reaching the
// handler: the caller stopped waiting before the frame arrived, so running it
// would only take a slot from a live call. A deadline still in the future is
// served normally, which is what makes the first case about the deadline rather
// than about the metadata block being rejected.
TEST(RpcServerMetadataTest, AnswersAnExpiredDeadlineWithoutDispatching) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    std::atomic<int> handled{0};
    const auto echo = [&handled](std::string_view, BufferView request) -> Expected<Buffer> {
        handled.fetch_add(1);
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer expired = encode_request_with_deadline("Echo", 31, now_unix_ms() - 1000);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), expired.data(), expired.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(expired.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::UNARY_RESPONSE);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(header.request_id, 31U);
    EXPECT_EQ(handled.load(), 0);

    const Buffer fresh = encode_request_with_deadline("Echo", 32, now_unix_ms() + 30000);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), fresh.data(), fresh.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(fresh.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 32U);
    EXPECT_EQ(payload, "hello");
    EXPECT_EQ(handled.load(), 1);

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The channel attaches its own call deadline once the peer speaks version 2, so a
// plain call over the negotiated connection still succeeds and the version is
// what the range says, not what the caller assumed.
TEST(RpcServerMetadataTest, ChannelSendsMetadataOnlyAtVersionTwo) {
    RpcServer server(1);
    const auto echo = [](std::string_view, BufferView request) -> Expected<Buffer> {
        Buffer response;
        response.append(request);
        return response;
    };
    ASSERT_TRUE(server.register_service("Echo", echo).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id[0] = 0x5A;
    channel.set_trace_context(trace_id, 0x99ULL);

    Buffer request;
    request.append(std::string_view("with trace"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response->to_string(), "with trace");
    EXPECT_EQ(channel.negotiated_version(), tinyrpc::RPC_PROTOCOL_VERSION);

    channel.clear_trace_context();
    const auto untraced = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(untraced.has_value()) << std::string(tinyrpc::to_string(untraced.error()));
    EXPECT_EQ(untraced->to_string(), "with trace");

    server.stop();
}

// A handler that is still running when the deadline passes is cut off: the timer
// answers DEADLINE_EXCEEDED through the same reply-once gate, so the caller stops
// waiting and the connection window slot comes back. The handler itself cannot be
// interrupted, and the reply it would have sent is dropped.
TEST(RpcServerDeadlineTest, ExpiresAnAsyncHandlerThatNeverReplies) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    const auto slow = [](RpcServer::RequestContext context, Buffer) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        context.reply(Buffer{});
    };
    ASSERT_TRUE(server.register_async_service("Slow", slow).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 41, now_unix_ms() + 50);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(header.request_id, 41U);

    // The slot returns to the window even though the handler never answered.
    bool released = false;
    for (int spin = 0; spin < 300 && !released; ++spin) {
        released = server.inflight_requests() == 0;
        if (!released) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    EXPECT_TRUE(released);

    client->reset();
    server.stop();
}

// A handler that answers inside the deadline wins, and the timer that was armed
// for it must not produce a second response for the same request id.
TEST(RpcServerDeadlineTest, AnswersOnceWhenTheHandlerWins) {
    RpcServer::Options options;
    options.worker_count = 1;
    RpcServer server(1, options);
    ASSERT_TRUE(server
                    .register_async_service("Fast",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                Buffer response;
                                                response.append(std::string_view("done"));
                                                context.reply(std::move(response));
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Fast", 42, now_unix_ms() + 50);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(payload, "done");

    // Well past the deadline: a duplicated answer would already be on the wire.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::uint8_t extra[64];
    EXPECT_LE(tinyrpc::test::recv_bytes(client->get(), extra, sizeof(extra), 0), 0);

    client->reset();
    server.stop();
}

// One trace across two hops: the client sets a trace id, the first server forwards
// it while serving, and the second server reports what it received. The relay is an
// async handler because that is the path that sees the incoming metadata.
TEST(RpcServerMetadataTest, ForwardsTraceContextToADownstreamHop) {
    RpcServer::Options options;
    options.worker_count = 1;

    RpcServer downstream(1, options);
    const auto report = [](RpcServer::RequestContext context, Buffer) {
        Buffer response;
        response.append(tinyrpc::codec::trace_log_fields(context.metadata()));
        context.reply(std::move(response));
    };
    ASSERT_TRUE(downstream.register_async_service("Report", report).has_value());
    ASSERT_TRUE(downstream.start("127.0.0.1", 0).has_value());
    downstream.start_background();

    RpcChannel forward("127.0.0.1", downstream.port(), 2000);
    RpcServer first(1, options);
    const auto relay = [&forward](RpcServer::RequestContext context, Buffer) {
        // Same trace, new span: the hop is visible without breaking the trace.
        forward.set_trace_context(tinyrpc::codec::child_metadata(context.metadata(), 0x31));
        Buffer request;
        context.reply(forward.call("Report", "Report", request.view()));
    };
    ASSERT_TRUE(first.register_async_service("Relay", relay).has_value());
    ASSERT_TRUE(first.start("127.0.0.1", 0).has_value());
    first.start_background();

    RpcChannel client("127.0.0.1", first.port(), 3000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x11);
    client.set_trace_context(trace_id, 0x21);

    Buffer request;
    request.append(std::string_view("go"));
    const auto response = client.call("Relay", "Relay", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    const std::string reported = response->to_string();
    EXPECT_NE(reported.find("trace=11111111111111111111111111111111"), std::string::npos)
        << reported;
    // The second hop reports the span the first hop invented, not the client's.
    EXPECT_NE(reported.find("span=0000000000000031"), std::string::npos) << reported;

    first.stop();
    downstream.stop();
}

// A version 1 request: no metadata block, the shape a peer that negotiated 1 sends.
Buffer encode_plain_request(const char* service, std::uint64_t request_id, const char* body) {
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(header, BufferView(service),
                                                     BufferView("Echo"), BufferView(body), encoded);
    (void)result;
    return encoded;
}

// A request carrying trace ids and no deadline, which is the version 2 frame shape
// for a caller that only wants its calls correlated.
Buffer encode_traced_request(const char* service, std::uint64_t request_id,
                             const tinyrpc::codec::TraceId& trace_id, std::uint64_t span_id) {
    tinyrpc::codec::FrameMetadata metadata;
    metadata.trace_id = trace_id;
    metadata.span_id = span_id;
    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    Buffer encoded;
    const auto result = tinyrpc::codec::encode_frame(
        header, metadata, BufferView(service), BufferView("Echo"), BufferView("hello"), encoded);
    (void)result;
    return encoded;
}

// Keeps what the pipeline handed it, see collecting_exporter.hpp.
using tinyrpc::testing::CollectingExporter;

Expected<Buffer> echo_service(std::string_view, BufferView request) {
    Buffer response;
    response.append(request);
    return response;
}

// A peer that negotiated version 1 has declared it will not send the metadata block.
// A frame carrying one is refused, and the same socket keeps serving the shape the
// peer did promise: the verdict is per connection and per frame, not a hang up.
TEST(RpcServerNegotiationStateTest, ServesMetadataOnTheOnlyVersion) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer ping = encode_ping(51, {1, 1});
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), ping.data(), ping.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(ping.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::PING);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x22);
    const Buffer traced = encode_traced_request("Echo", 52, trace_id, 0x53);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), traced.data(), traced.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(traced.size()));
    // The block is part of the version that PING just settled, so the frame is served
    // rather than refused for contradicting its own handshake.
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.type, tinyrpc::codec::MessageType::UNARY_RESPONSE);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 52U);

    // A frame without the block takes the same path on the same socket.
    const Buffer plain = encode_plain_request("Echo", 53, "still here");
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), plain.data(), plain.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(plain.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 53U);
    EXPECT_EQ(payload, "still here");

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// The other half of the same rule: once the overlap reaches the metadata version, the
// block is exactly what the peer promised to send and it is served.
TEST(RpcServerNegotiationStateTest, AcceptsMetadataAfterNegotiating) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());

    const Buffer ping =
        encode_ping(61, {tinyrpc::RPC_PROTOCOL_VERSION, tinyrpc::RPC_PROTOCOL_VERSION});
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), ping.data(), ping.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(ping.size()));
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x33);
    const Buffer traced = encode_traced_request("Echo", 62, trace_id, 0x63);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), traced.data(), traced.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(traced.size()));
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(header.request_id, 62U);
    EXPECT_EQ(payload, "hello");

    client->reset();
    reactor.stop();
    loop.join();
    server.stop();
}

// One served request produces one span, and it carries the ids the caller chose, so a
// collector can join the span to the client's log lines.
TEST(RpcServerTraceTest, ExportsASampledSpanForAServedRequest) {
    RpcServer::Options options;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x44);
    channel.set_trace_context(trace_id, 0x55);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    ASSERT_TRUE(exporter->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    EXPECT_EQ(spans[0].trace_id, trace_id);
    // The caller's span id is the parent of this one, not this one: one hop is two spans
    // joined by a parent link. The server's own id is minted, so two hops cannot collide.
    EXPECT_EQ(spans[0].parent_span_id, 0x55U);
    EXPECT_NE(spans[0].span_id, 0x55U);
    EXPECT_NE(spans[0].span_id, 0U);
    EXPECT_EQ(spans[0].service, "Echo");
    EXPECT_EQ(spans[0].method, "Echo");
    EXPECT_EQ(spans[0].status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_GT(spans[0].start_unix_ns, 0U);

    // Still one after the answer: nothing exports a second time behind the caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(exporter->count(), 1U);

    server.stop();
}

// A sampler that says no keeps the request path exactly as cheap as an untraced
// server: the call still succeeds and nothing is exported.
TEST(RpcServerTraceTest, ExportsNothingWhenTheSamplerSaysNo) {
    RpcServer::Options options;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::NeverSampleSampler>();
    RpcServer server(1, options);
    std::atomic<int> handled{0};
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [&handled](std::string_view, BufferView request) {
                                          handled.fetch_add(1);
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x66);
    channel.set_trace_context(trace_id, 0x77);
    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(handled.load(), 1);
    EXPECT_EQ(exporter->count(), 0U);

    server.stop();
}

// A request the deadline timer cut off produces one span, not one for the timer and
// one for the handler that answers late: the reply-once gate is what makes the
// exporter see a single outcome.
TEST(RpcServerTraceTest, ExportsOneSpanForADeadlineExpiredAsyncRequest) {
    RpcServer::Options options;
    options.worker_count = 1;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server
                    .register_async_service("Slow",
                                            [](RpcServer::RequestContext context, Buffer) {
                                                std::this_thread::sleep_for(
                                                    std::chrono::milliseconds(400));
                                                context.reply(Buffer{});
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Slow", 71, now_unix_ms() + 50);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);

    ASSERT_TRUE(exporter->wait_for_count(1));
    std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    EXPECT_EQ(spans[0].status, tinyrpc::codec::RpcStatus::DEADLINE_EXCEEDED);
    EXPECT_EQ(spans[0].service, "Slow");

    // The handler answers well after the cut off; that answer must not export a
    // second span for the same request.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    EXPECT_EQ(exporter->count(), 1U);

    client->reset();
    server.stop();
}

// A caller that sends no ids still gets a traced request: the server mints them, so
// the span exists and the handler can forward the same trace downstream.
TEST(RpcServerTraceTest, MintsIdsForAPeerThatSentNone) {
    RpcServer::Options options;
    options.worker_count = 1;
    auto exporter = std::make_shared<CollectingExporter>();
    options.exporter = exporter;
    RpcServer server(1, options);
    std::atomic<bool> saw_ids{false};
    ASSERT_TRUE(server
                    .register_async_service("Report",
                                            [&saw_ids](RpcServer::RequestContext context, Buffer) {
                                                saw_ids.store(
                                                    context.metadata().trace_id.has_value() &&
                                                    context.metadata().span_id.has_value());
                                                context.reply(Buffer{});
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(client.has_value());
    const Buffer request = encode_request_with_deadline("Report", 81, now_unix_ms() + 30000);
    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), request.data(), request.size(),
                                        tinyrpc::SEND_NO_SIGNAL_FLAGS),
              static_cast<ssize_t>(request.size()));

    tinyrpc::codec::FrameHeader header;
    std::string payload;
    ASSERT_TRUE(read_frame(client->get(), header, payload));
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);

    ASSERT_TRUE(exporter->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> spans = exporter->snapshot();
    ASSERT_EQ(spans.size(), 1U);
    // Minted, not zero: an all zero id is what "no trace" means on the wire.
    bool trace_id_is_zero = true;
    for (const std::uint8_t byte : spans[0].trace_id) {
        trace_id_is_zero = trace_id_is_zero && byte == 0;
    }
    EXPECT_FALSE(trace_id_is_zero);
    EXPECT_NE(spans[0].span_id, 0U);
    // The handler saw the same ids, which is what lets it continue the trace.
    EXPECT_TRUE(saw_ids.load());

    client->reset();
    server.stop();
}

// The client side of a traced hop: the channel records the call under the ids it
// sent, and the server records the same hop under the same ids. The kind is what
// tells the two records apart in a collector.
TEST(RpcChannelTraceTest, RecordsBothSidesOfOneHop) {
    RpcServer::Options options;
    auto server_spans = std::make_shared<CollectingExporter>();
    options.exporter = server_spans;
    options.sampler = std::make_shared<tinyrpc::trace::AlwaysOnSampler>();
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), client_spans);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x5C);
    channel.set_trace_context(trace_id, 0x5D);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    // The channel exports before call() returns; the server exports on its reactor.
    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_EQ(client[0].kind, tinyrpc::trace::SpanKind::CLIENT);
    EXPECT_EQ(client[0].trace_id, trace_id);
    EXPECT_EQ(client[0].span_id, 0x5DU);
    EXPECT_EQ(client[0].status, tinyrpc::codec::RpcStatus::OK);

    ASSERT_TRUE(server_spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> server_side = server_spans->snapshot();
    ASSERT_EQ(server_side.size(), 1U);
    EXPECT_EQ(server_side[0].kind, tinyrpc::trace::SpanKind::SERVER);
    EXPECT_EQ(server_side[0].trace_id, client[0].trace_id);
    // Same hop, two spans: the client's span is the parent of the server's, and the server
    // mints an id of its own rather than borrowing the caller's.
    EXPECT_EQ(server_side[0].parent_span_id, client[0].span_id);
    EXPECT_NE(server_side[0].span_id, client[0].span_id);

    server.stop();
}

// A channel nobody set a context on still produces a traced call: it mints the ids,
// sends them, and the server picks them up. Without that, outbound tracing would
// require every call site to invent a trace id first.
TEST(RpcChannelTraceTest, StartsATraceWhenTheCallerSetNone) {
    RpcServer::Options options;
    auto server_spans = std::make_shared<CollectingExporter>();
    options.exporter = server_spans;
    RpcServer server(1, options);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(nullptr, client_spans);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));

    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_NE(client[0].trace_id, tinyrpc::codec::TraceId{});
    EXPECT_NE(client[0].span_id, 0U);

    ASSERT_TRUE(server_spans->wait_for_count(1));
    const std::vector<tinyrpc::trace::SpanRecord> server_side = server_spans->snapshot();
    ASSERT_EQ(server_side.size(), 1U);
    // The server span is under the trace the channel minted, which is the whole point
    // of minting it on the client.
    EXPECT_EQ(server_side[0].trace_id, client[0].trace_id);

    server.stop();
}

// A channel whose sampler says no records nothing, and still sends whatever context
// the caller set: the sampler is about exporting, not about propagating.
TEST(RpcChannelTraceTest, ExportsNothingWhenTheSamplerSaysNo) {
    RpcServer server(1);
    ASSERT_TRUE(server.register_service("Echo", echo_service).has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::NeverSampleSampler>(),
                               client_spans);

    tinyrpc::codec::TraceId trace_id{};
    trace_id.fill(0x6C);
    channel.set_trace_context(trace_id, 0x6D);

    Buffer request;
    request.append(std::string_view("hello"));
    const auto response = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(client_spans->count(), 0U);

    server.stop();
}

// A failed call is a span too: the status is the reason to collect client spans in
// the first place, and the mapping has to agree with what the server would have said.
TEST(RpcChannelTraceTest, RecordsAFailedCallWithItsStatus) {
    RpcServer server(1);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    server.start_background();

    auto client_spans = std::make_shared<CollectingExporter>();
    RpcChannel channel("127.0.0.1", server.port(), 2000);
    channel.set_trace_pipeline(std::make_shared<tinyrpc::trace::AlwaysOnSampler>(), client_spans);

    Buffer request;
    const auto response = channel.call("Missing", "Any", request.view());
    ASSERT_FALSE(response.has_value());
    EXPECT_EQ(response.error(), ErrorCode::SERVICE_NOT_FOUND);

    const std::vector<tinyrpc::trace::SpanRecord> client = client_spans->snapshot();
    ASSERT_EQ(client.size(), 1U);
    EXPECT_EQ(client[0].status, tinyrpc::codec::RpcStatus::SERVICE_NOT_FOUND);
    EXPECT_EQ(client[0].kind, tinyrpc::trace::SpanKind::CLIENT);

    server.stop();
}

}  // namespace

// ---- merged from tests/rpc_server_startup_test.cpp ----
// Construction and start-up failures of RpcServer: the server has to report them
// instead of coming up half started.

namespace rpc_server_startup_test {

using tinyrpc::ErrorCode;
using tinyrpc::rpc::RpcServer;

TEST(RpcServerStartupTest, RefusesToStartWhenNoReactorCouldBeBuilt) {
    RpcServer none(0);
    const auto started = none.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::SOCKET_IO_ERROR);
}

TEST(RpcServerStartupTest, RefusesMoreReactorsThanTheLimit) {
    RpcServer too_many(tinyrpc::SERVER_MAX_ENDPOINT_COUNT + 1);
    const auto started = too_many.start("127.0.0.1", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::SOCKET_IO_ERROR);
}

TEST(RpcServerStartupTest, ReportsASharedListenerThatCannotBind) {
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());

    RpcServer server(2);
    const auto started = server.start("127.0.0.1", port.value());
    ASSERT_FALSE(started.has_value());
    // The failed start leaves the pool exactly as it was: no port to report.
    EXPECT_EQ(server.port(), 0U);
}

}  // namespace rpc_server_startup_test

// ---- merged from tests/rpc_frame_wire_test.cpp ----
// Frames the server has to answer without ever entering the request path: a ping
// that carries no usable range, a frame type a request channel never sends, and
// a request naming a service nobody registered.

namespace rpc_frame_wire_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::rpc::RpcServer;

class RpcWireTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    // Reads one frame, or reports CONNECTION_CLOSED when the peer hung up first.
    static tinyrpc::Expected<tinyrpc::codec::Frame> read_frame(int fd) {
        Buffer incoming;
        for (int attempt = 0; attempt < 40; ++attempt) {
            const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
            if (decoded.has_value()) {
                return decoded.value();
            }
            if (decoded.error() != ErrorCode::TRUNCATED) {
                return decoded.error();
            }
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 50) <= 0) {
                continue;
            }
            std::uint8_t chunk[512];
            const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
            if (received <= 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            incoming.append(BufferView(chunk, static_cast<std::size_t>(received)));
        }
        return ErrorCode::CONNECTION_TIMEOUT;
    }

    static void write_frame(int fd, const tinyrpc::codec::FrameHeader& header, BufferView service,
                            BufferView method, BufferView payload) {
        Buffer encoded;
        ASSERT_TRUE(
            tinyrpc::codec::encode_frame(header, service, method, payload, encoded).has_value());
        ASSERT_EQ(tinyrpc::test::send_bytes(fd, encoded.data(), encoded.size(),
                                            tinyrpc::SEND_NO_SIGNAL_FLAGS),
                  static_cast<ssize_t>(encoded.size()));
    }

    // The encoder refuses a ping whose payload is not exactly one version range,
    // so a peer that sends a short one has to be imitated by hand: two zero
    // length prefixes and no payload.
    static void write_short_ping(int fd, const tinyrpc::codec::FrameHeader& header) {
        std::vector<std::uint8_t> bytes(tinyrpc::codec::frame_total_size(0, 0, 0), 0);
        tinyrpc::codec::FrameHeader announced = header;
        announced.frame_size = static_cast<std::uint32_t>(bytes.size());
        tinyrpc::codec::encode_frame_header(announced, bytes.data());
        ASSERT_TRUE(
            tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(bytes.data(), bytes.size()))
                .has_value());
        ASSERT_EQ(tinyrpc::test::send_bytes(fd, bytes.data(), bytes.size(),
                                            tinyrpc::SEND_NO_SIGNAL_FLAGS),
                  static_cast<ssize_t>(bytes.size()));
    }

    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(RpcWireTest, RejectsAPingThatCarriesNoRange) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000);
    ASSERT_TRUE(socket.has_value());

    tinyrpc::codec::FrameHeader header;
    header.type = tinyrpc::codec::MessageType::PING;
    header.request_id = 11;
    write_short_ping(socket->get(), header);

    const auto answer = read_frame(socket->get());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(answer.value().header.status, tinyrpc::codec::RpcStatus::INVALID_REQUEST);
    EXPECT_EQ(answer.value().header.request_id, 11U);
    // The server still reports its own range so the peer can retry.
    EXPECT_EQ(answer.value().payload.size(), tinyrpc::RPC_PING_PAYLOAD_SIZE);
}

TEST_F(RpcWireTest, NegotiatesThenRefusesAnUnknownService) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000);
    ASSERT_TRUE(socket.has_value());

    std::uint8_t range[tinyrpc::RPC_PING_PAYLOAD_SIZE];
    tinyrpc::codec::encode_version_range(
        tinyrpc::codec::ProtocolVersionRange{tinyrpc::RPC_PROTOCOL_VERSION_MIN,
                                             tinyrpc::RPC_PROTOCOL_VERSION_MAX},
        range);
    tinyrpc::codec::FrameHeader ping;
    ping.type = tinyrpc::codec::MessageType::PING;
    ping.request_id = 21;
    write_frame(socket->get(), ping, BufferView{}, BufferView{}, BufferView(range, sizeof(range)));

    const auto negotiated = read_frame(socket->get());
    ASSERT_TRUE(negotiated.has_value()) << std::string(tinyrpc::to_string(negotiated.error()));
    EXPECT_EQ(negotiated.value().header.status, tinyrpc::codec::RpcStatus::OK);

    tinyrpc::codec::FrameHeader request;
    request.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
    request.request_id = 22;
    write_frame(socket->get(), request, BufferView("NoSuchService"), BufferView("NoSuchMethod"),
                BufferView{});
    const auto answer = read_frame(socket->get());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(answer.value().header.status, tinyrpc::codec::RpcStatus::SERVICE_NOT_FOUND);
}

TEST_F(RpcWireTest, DropsAConnectionThatSendsAResponseFrame) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", server_.port(), 1000);
    ASSERT_TRUE(socket.has_value());

    tinyrpc::codec::FrameHeader response;
    response.type = tinyrpc::codec::MessageType::UNARY_RESPONSE;
    response.request_id = 31;
    write_frame(socket->get(), response, BufferView{}, BufferView{}, BufferView{});

    // A response frame is never accepted from a peer, so the socket is closed
    // without an answer.
    EXPECT_FALSE(read_frame(socket->get()).has_value());
    EXPECT_EQ(server_.request_count(), 0U);
}

}  // namespace rpc_frame_wire_test

// ---- merged from tests/rpc_status_matrix_test.cpp ----
// Drives one RPC round trip per application status so the two conversion tables
// (error -> wire status on the server, wire status -> error on the client) and
// the metric status labels are all checked against the real wire format.

namespace rpc_status_matrix_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::metrics::Registry;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

// Method name to handler outcome, so one service can serve every status.
Expected<Buffer> outcome_for(std::string_view method) {
    if (method == "invalid") {
        return ErrorCode::INVALID_ARGUMENT;
    }
    if (method == "deadline") {
        return ErrorCode::DEADLINE_EXCEEDED;
    }
    if (method == "exhausted") {
        return ErrorCode::RESOURCE_EXHAUSTED;
    }
    if (method == "overloaded") {
        return ErrorCode::OVERLOADED;
    }
    if (method == "unsupported") {
        return ErrorCode::NOT_SUPPORTED;
    }
    if (method == "cancelled") {
        return ErrorCode::RPC_CANCELLED;
    }
    if (method == "broken") {
        return ErrorCode::IO_ERROR;
    }
    if (method == "notfound") {
        return ErrorCode::METHOD_NOT_FOUND;
    }
    Buffer response;
    response.append(std::string_view("ok"));
    return response;
}

class RpcStatusMatrixTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(server_
                        .register_service(
                            "Status",
                            [](std::string_view method, BufferView request) -> Expected<Buffer> {
                                (void)request;
                                return outcome_for(method);
                            })
                        .has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        server_.set_metrics(&registry_);
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    ErrorCode call(std::string_view method) {
        RpcChannel channel("127.0.0.1", server_.port(), 2000);
        const Buffer request;
        const auto response = channel.call("Status", method, request.view());
        if (response.has_value()) {
            return ErrorCode::OK;
        }
        return response.error();
    }

    DefaultReactor reactor_;
    Registry registry_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(RpcStatusMatrixTest, RoundTripsEveryApplicationStatus) {
    EXPECT_EQ(call("ok"), ErrorCode::OK);
    // INVALID_REQUEST on the wire is reported as INVALID_ARGUMENT locally.
    EXPECT_EQ(call("invalid"), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(call("deadline"), ErrorCode::DEADLINE_EXCEEDED);
    // A spent budget and a busy peer keep their own statuses end to end, which is what lets a
    // caller tell "ask again" from "ask somewhere else".
    EXPECT_EQ(call("exhausted"), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(call("overloaded"), ErrorCode::OVERLOADED);
    EXPECT_EQ(call("unsupported"), ErrorCode::NOT_SUPPORTED);
    EXPECT_EQ(call("cancelled"), ErrorCode::RPC_CANCELLED);
    // Anything without a dedicated status collapses into INTERNAL_ERROR.
    EXPECT_EQ(call("broken"), ErrorCode::INTERNAL_ERROR);
    // A service that reports a missing method is passed through unchanged.
    EXPECT_EQ(call("notfound"), ErrorCode::METHOD_NOT_FOUND);
}

TEST_F(RpcStatusMatrixTest, UnknownServiceMapsToServiceNotFound) {
    RpcChannel channel("127.0.0.1", server_.port(), 2000);
    const Buffer request;
    EXPECT_EQ(channel.call("Missing", "Echo", request.view()).error(),
              ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(RpcStatusMatrixTest, LabelsEveryStatusInTheMetricsRegistry) {
    EXPECT_EQ(call("ok"), ErrorCode::OK);
    EXPECT_EQ(call("invalid"), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(call("deadline"), ErrorCode::DEADLINE_EXCEEDED);
    EXPECT_EQ(call("exhausted"), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(call("overloaded"), ErrorCode::OVERLOADED);
    EXPECT_EQ(call("unsupported"), ErrorCode::NOT_SUPPORTED);
    EXPECT_EQ(call("cancelled"), ErrorCode::RPC_CANCELLED);
    EXPECT_EQ(call("broken"), ErrorCode::INTERNAL_ERROR);

    const std::string endpoint = "127.0.0.1:" + std::to_string(server_.port());
    const std::string rendered = registry_.render();
    for (const std::string_view label :
         {"ok", "invalid_request", "deadline_exceeded", "overloaded", "resource_exhausted",
          "not_supported", "cancelled", "internal_error"}) {
        const std::string series = "tinyrpc_rpc_status_total{endpoint=\"" + endpoint +
                                   "\",status=\"" + std::string(label) + "\"}";
        EXPECT_NE(rendered.find(series), std::string::npos) << series;
    }
}

TEST(RpcServerBindTest, ReportsAPortThatIsAlreadyInUse) {
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());

    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    const auto started = server.start("127.0.0.1", port.value());
    EXPECT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(server.port(), 0U);
}

TEST(RpcServerBindTest, RejectsAnAddressThatIsNotALiteral) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    const auto started = server.start("localhost", 0);
    EXPECT_FALSE(started.has_value());
}

}  // namespace rpc_status_matrix_test

namespace {

void serve_echo(RpcServer& server) {
    const Expected<void> echo = server.register_service(
        "Echo", [](std::string_view method, BufferView request) -> Expected<Buffer> {
            if (method != "Echo") {
                return ErrorCode::METHOD_NOT_FOUND;
            }
            Buffer response;
            response.append(std::string_view("pong:"));
            response.append(request);
            return response;
        });
    ASSERT_TRUE(echo.has_value());
}

}  // namespace

// The chain is what makes auth a link instead of an edit to the request path: the same
// server refuses a call with no credential, accepts one with a known credential, and
// names the caller, all without a handler knowing that any of it happened.
TEST(RpcServerInterceptorTest, RefusesWithoutACredentialAndAcceptsWithOne) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    auto capture = std::make_shared<AuditCapture>();
    tinyrpc::rpc::AuthOptions auth;
    auth.credentials.push_back(tinyrpc::rpc::Credential{"s3cret", "svc-a"});

    RpcServer::Options options;
    // Audit first, so it is outermost and sees the refusals the auth link issues.
    options.interceptors.add(
        tinyrpc::rpc::make_audit_interceptor([capture](const tinyrpc::rpc::AuditRecord& record) {
            std::lock_guard<std::mutex> lock(capture->mutex);
            capture->records.push_back(record);
        }));
    options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(std::move(auth)));

    RpcServer server(reactor, std::move(options));
    serve_echo(server);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));

    const auto refused = channel.call("Echo", "Echo", request.view());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::UNAUTHENTICATED);

    // A client link attaches the credential; the channel picks the chain up on its next
    // call, which is the whole point of the metadata block being built before the frame.
    tinyrpc::rpc::InterceptorChain links;
    links.add([](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) {
        context.metadata.auth_token = std::string("s3cret");
        return next();
    });
    channel.set_interceptors(std::move(links));

    const auto served = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "pong:ping");

    const std::vector<tinyrpc::rpc::AuditRecord> records = capture->snapshot();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].outcome, ErrorCode::UNAUTHENTICATED);
    EXPECT_EQ(records[0].caller, "");
    EXPECT_EQ(records[1].outcome, ErrorCode::OK);
    EXPECT_EQ(records[1].caller, "svc-a");
    EXPECT_EQ(records[1].service, "Echo");

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerInterceptorTest, AuditRecordsAdmissionRefusalOnce) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    auto capture = std::make_shared<AuditCapture>();
    auto handled = std::make_shared<std::atomic<int>>(0);
    tinyrpc::rpc::AuthOptions auth;
    auth.credentials.push_back(tinyrpc::rpc::Credential{"s3cret", "svc-a"});
    RpcServer::Options options;
    options.worker_count = 1;
    options.interceptors.add(
        tinyrpc::rpc::make_audit_interceptor([capture](const tinyrpc::rpc::AuditRecord& record) {
            std::lock_guard<std::mutex> lock(capture->mutex);
            capture->records.push_back(record);
        }));
    options.interceptors.add(tinyrpc::rpc::make_auth_interceptor(std::move(auth)));

    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service("Echo",
                                            [handled](RpcServer::RequestContext context, Buffer) {
                                                handled->fetch_add(1, std::memory_order_relaxed);
                                                Buffer response;
                                                response.append(std::string_view("ok"));
                                                context.reply(std::move(response));
                                            })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto first = channel.call("Echo", "Any", request.view());
    ASSERT_FALSE(first.has_value());
    EXPECT_EQ(first.error(), ErrorCode::UNAUTHENTICATED);
    const auto second = channel.call("Echo", "Any", request.view());
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::UNAUTHENTICATED);
    EXPECT_EQ(handled->load(std::memory_order_relaxed), 0);
    EXPECT_EQ(server.request_count(), 2U);
    EXPECT_EQ(server.failure_count(), 2U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    std::vector<tinyrpc::rpc::AuditRecord> records = capture->snapshot();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].outcome, ErrorCode::UNAUTHENTICATED);
    EXPECT_EQ(records[1].outcome, ErrorCode::UNAUTHENTICATED);

    tinyrpc::rpc::InterceptorChain links;
    links.add([](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) {
        context.metadata.auth_token = std::string("s3cret");
        return next();
    });
    channel.set_interceptors(std::move(links));
    const auto served = channel.call("Echo", "Any", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "ok");
    EXPECT_EQ(handled->load(std::memory_order_relaxed), 1);
    records = capture->snapshot();
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(records[2].outcome, ErrorCode::OK);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerFacadeTest, IntrospectsServicesAndManagesWorkers) {
    RpcServer::Options options;
    options.worker_count = 2;
    RpcServer server(1, options);
    EXPECT_TRUE(server.service_names().empty());
    ASSERT_TRUE(
        server
            .register_mixed_service(
                "Mixed",
                [](std::string_view, tinyrpc::BufferView request, Buffer& out) -> Expected<void> {
                    out.append(request);
                    return tinyrpc::make_ok();
                },
                [](RpcServer::ServerStream stream) { (void)stream.finish(); })
            .has_value());
    const std::vector<std::string> names = server.service_names();
    ASSERT_EQ(names.size(), 1U);
    EXPECT_EQ(names[0], "Mixed");
    EXPECT_TRUE(server.validate_service_workers().has_value());
    EXPECT_TRUE(server.start_service_pools().has_value());
    EXPECT_TRUE(server.start_workers().has_value());
    EXPECT_NE(server.workers_for("Mixed"), nullptr);
    EXPECT_NE(server.connections(), nullptr);
    tinyrpc::metrics::Registry registry;
    server.publish_pool_metrics(registry);
}

// Capacity of zero is the smallest case of "the link refuses before the handler runs",
// and it is deterministic: no thread scheduling can make it pass by accident.
TEST(RpcServerInterceptorTest, RefusesACallTheLimitLinkHasNoCapacityFor) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    RpcServer::Options options;
    options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(
        std::make_shared<tinyrpc::rpc::ConcurrencyLimiter>(0)));

    RpcServer server(reactor, std::move(options));
    serve_echo(server);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));
    const auto refused = channel.call("Echo", "Echo", request.view());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerInterceptorTest, PeerLimitHoldsConnectionSlotUntilCallFinishes) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::governance::PeerLimitOptions peer_options;
    peer_options.rate_per_second = 1.0e6;
    peer_options.burst = 1.0e6;
    peer_options.max_in_flight_per_connection = 1;
    auto limiter = std::make_shared<tinyrpc::governance::PeerRateLimiter>(peer_options);
    auto started = std::make_shared<std::atomic<bool>>(false);
    auto release = std::make_shared<std::atomic<bool>>(false);

    RpcServer::Options options;
    options.worker_count = 2;
    // This case wires its own limiter to watch the connection slot, so the server must not
    // add a second one: two buckets over one stream would each see half the calls and this
    // assertion about the in-flight cap would be measuring the wrong limiter.
    options.use_peer_limit = false;
    options.interceptors.add(tinyrpc::rpc::make_peer_limit_interceptor(limiter));
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_async_service(
                        "Held",
                        [started, release](RpcServer::RequestContext context, Buffer) {
                            started->store(true, std::memory_order_release);
                            while (!release->load(std::memory_order_acquire)) {
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            Buffer response;
                            response.append(std::string_view("done"));
                            context.reply(std::move(response));
                        })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    const auto peer = tinyrpc::connect_tcp("127.0.0.1", server.port());
    ASSERT_TRUE(peer.has_value());
    const auto encode_request = [](std::uint64_t request_id) {
        tinyrpc::codec::FrameHeader header;
        header.type = tinyrpc::codec::MessageType::UNARY_REQUEST;
        header.request_id = request_id;
        Buffer encoded;
        (void)tinyrpc::codec::encode_frame(header, BufferView("Held"), BufferView("Work"),
                                           BufferView("body"), encoded);
        return encoded;
    };
    const auto send_request = [&](std::uint64_t request_id) {
        const Buffer encoded = encode_request(request_id);
        EXPECT_EQ(tinyrpc::test::send_bytes(peer->get(), encoded.data(), encoded.size(),
                                            tinyrpc::SEND_NO_SIGNAL_FLAGS),
                  static_cast<ssize_t>(encoded.size()));
    };

    send_request(801);
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));

    Buffer incoming;
    tinyrpc::codec::FrameHeader header;
    std::string payload;
    send_request(802);
    ASSERT_TRUE(read_frame(peer->get(), incoming, header, payload));
    EXPECT_EQ(header.request_id, 802U);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::RESOURCE_EXHAUSTED);

    release->store(true, std::memory_order_release);
    ASSERT_TRUE(read_frame(peer->get(), incoming, header, payload));
    EXPECT_EQ(header.request_id, 801U);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(payload, "done");

    send_request(803);
    ASSERT_TRUE(read_frame(peer->get(), incoming, header, payload));
    EXPECT_EQ(header.request_id, 803U);
    EXPECT_EQ(header.status, tinyrpc::codec::RpcStatus::OK);
    EXPECT_EQ(payload, "done");

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerInterceptorTest, ThrowingSyncInterceptorBeforeNextRepliesInternalError) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    RpcServer::Options options;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) -> Expected<Buffer> {
            if (context.method == "Boom") {
                throw std::runtime_error("interceptor before next");
            }
            return next();
        });

    RpcServer server(reactor, std::move(options));
    serve_echo(server);
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));

    const auto refused = channel.call("Echo", "Boom", request.view());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server.failure_count(), 1U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    const auto served = channel.call("Echo", "Echo", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "pong:ping");

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerInterceptorTest, ThrowingSyncInterceptorAfterNextRepliesInternalError) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    RpcServer::Options options;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) -> Expected<Buffer> {
            Expected<Buffer> outcome = next();
            if (context.method == "After") {
                throw std::runtime_error("interceptor after next");
            }
            return outcome;
        });

    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(server
                    .register_service("Svc",
                                      [](std::string_view, BufferView request) -> Expected<Buffer> {
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 2000);
    Buffer request;
    request.append(std::string_view("ping"));

    const auto failed = channel.call("Svc", "After", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(server.failure_count(), 1U);
    EXPECT_EQ(server.inflight_requests(), 0U);
    EXPECT_TRUE(channel.connected());

    const auto served = channel.call("Svc", "Ok", request.view());
    ASSERT_TRUE(served.has_value()) << std::string(tinyrpc::to_string(served.error()));
    EXPECT_EQ(served.value().to_string(), "ping");

    reactor.stop();
    loop.join();
    server.stop();
}

TEST(RpcServerFacadeTest, ThrowingInvokeUnaryReturnsInternalError) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server
                    .register_service("Boom",
                                      [](std::string_view, BufferView) -> Expected<Buffer> {
                                          throw std::runtime_error("invoke unary boom");
                                      })
                    .has_value());
    ASSERT_TRUE(
        server
            .register_in_place_service("Encode",
                                       [](std::string_view, BufferView, Buffer&) -> Expected<void> {
                                           throw std::runtime_error("invoke in place boom");
                                       })
            .has_value());
    Buffer request;
    request.append(std::string_view("ping"));

    const Expected<Buffer> failed = server.invoke_unary("Boom", "Boom", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);

    const Expected<Buffer> in_place = server.invoke_unary("Encode", "Encode", request.view());
    ASSERT_FALSE(in_place.has_value());
    EXPECT_EQ(in_place.error(), ErrorCode::INTERNAL_ERROR);
}

TEST(RpcServerFacadeTest, ThrowingInvokeUnaryInterceptorReturnsInternalError) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer::Options options;
    options.interceptors.add(
        [](tinyrpc::rpc::CallContext&, const tinyrpc::rpc::Next& next) -> Expected<Buffer> {
            (void)next();
            throw std::runtime_error("invoke interceptor boom");
        });
    RpcServer server(reactor, std::move(options));
    ASSERT_TRUE(
        server
            .register_service(
                "Boom", [](std::string_view, BufferView) -> Expected<Buffer> { return Buffer{}; })
            .has_value());
    Buffer request;
    const Expected<Buffer> failed = server.invoke_unary("Boom", "Boom", request.view());
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
}

// A caller that answers many requests in a row hands the same buffer back each time, and the
// claim behind that is narrow enough to pin: the storage the reply lands in does not move and
// does not grow after the first call sized it.
TEST(RpcServerFacadeTest, InvokeUnaryIntoKeepsTheCallersBuffer) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server
                    .register_in_place_service(
                        "Echo",
                        [](std::string_view, BufferView request, Buffer& out) -> Expected<void> {
                            out.append(request);
                            return tinyrpc::make_ok();
                        })
                    .has_value());
    Buffer request;
    request.append(std::string_view("0123456789abcdef"));

    Buffer reply;
    const Expected<void> first = server.invoke_unary_into("Echo", "Echo", request.view(), reply);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(reply.to_string(), "0123456789abcdef");

    const std::uint8_t* storage = reply.data();
    const std::size_t capacity = reply.capacity();
    ASSERT_GT(capacity, 0U);

    for (int call = 0; call < 8; ++call) {
        const Expected<void> served =
            server.invoke_unary_into("Echo", "Echo", request.view(), reply);
        ASSERT_TRUE(served.has_value());
        EXPECT_EQ(reply.to_string(), "0123456789abcdef");
        EXPECT_EQ(reply.data(), storage);
        EXPECT_EQ(reply.capacity(), capacity);
    }
}

// A handler can write part of a reply and then fail. Those bytes must not survive into the next
// answer: a caller that ignores the error would otherwise send them under the next call's id.
TEST(RpcServerFacadeTest, InvokeUnaryIntoDropsAPartialReply) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server
                    .register_in_place_service(
                        "Half",
                        [](std::string_view, BufferView, Buffer& out) -> Expected<void> {
                            out.append(std::string_view("partial"));
                            return ErrorCode::INTERNAL_ERROR;
                        })
                    .has_value());
    Buffer request;
    Buffer reply;
    reply.append(std::string_view("stale"));

    const Expected<void> failed = server.invoke_unary_into("Half", "Half", request.view(), reply);
    ASSERT_FALSE(failed.has_value());
    EXPECT_EQ(failed.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_TRUE(reply.empty());
}

// A by-value registration still answers into the caller's buffer: there is one reply path, and
// which registration it found decides only whether a value is built on the way.
TEST(RpcServerFacadeTest, InvokeUnaryIntoAnswersAHandlerThatReturnsByValue) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    RpcServer server(reactor);
    ASSERT_TRUE(server
                    .register_service("Echo",
                                      [](std::string_view, BufferView request) -> Expected<Buffer> {
                                          Buffer response;
                                          response.append(request);
                                          return response;
                                      })
                    .has_value());
    Buffer request;
    request.append(std::string_view("ping"));

    Buffer reply;
    const Expected<void> first = server.invoke_unary_into("Echo", "Echo", request.view(), reply);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(reply.to_string(), "ping");

    const std::size_t capacity = reply.capacity();
    const Expected<void> second = server.invoke_unary_into("Echo", "Echo", request.view(), reply);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(reply.to_string(), "ping");
    EXPECT_EQ(reply.capacity(), capacity);
}
