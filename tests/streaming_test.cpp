#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/codec/compression.hpp"
#if defined(TINYRPC_TEST_COMPRESSION)
#include "tinyrpc/compress/internal/zstd_compressor.hpp"
#endif
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/interceptor.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

std::string_view view_of(const Buffer& buffer) {
    return std::string_view(reinterpret_cast<const char*>(buffer.data()), buffer.size());
}

// A stream service that answers every message with a prefix, so a reply says which stream
// and which message it belongs to. It ends when the peer half closes, which is the shape a
// request and answer stream has.
class EchoStreamService {
public:
    void attach(RpcServer& server, std::string name = "Echo") {
        const Expected<void> registered =
            server.register_stream_service(std::move(name), [this](RpcServer::ServerStream stream) {
                Buffer incoming;
                for (;;) {
                    const Expected<bool> next = stream.recv(incoming);
                    if (!next) {
                        ++failed_reads_;
                        last_failure_ = next.error();
                        (void)stream.fail(next.error());
                        return;
                    }
                    if (!next.value()) {
                        break;
                    }
                    Buffer reply;
                    reply.append(std::string_view("echo:"));
                    reply.append(incoming.view());
                    if (!stream.send(reply.view())) {
                        ++failed_writes_;
                        return;
                    }
                }
                (void)stream.finish();
                ++finished_;
            });
        registered_.store(registered.has_value());
    }

    bool registered() const { return registered_.load(); }
    int finished() const { return finished_.load(); }
    int failed_reads() const { return failed_reads_.load(); }
    int failed_writes() const { return failed_writes_.load(); }
    ErrorCode last_failure() const { return last_failure_.load(); }

private:
    std::atomic<bool> registered_{false};
    std::atomic<int> finished_{0};
    std::atomic<int> failed_reads_{0};
    std::atomic<int> failed_writes_{0};
    std::atomic<ErrorCode> last_failure_{ErrorCode::OK};
};

class RpcStreamTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        // A stream handler blocks between messages, so it needs a worker of its own.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, options);
        echo_.attach(*server_);
        ASSERT_TRUE(echo_.registered());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    EchoStreamService echo_;
    // What the handler saw when it was woken by something other than a message.
    std::atomic<ErrorCode> observed_{ErrorCode::OK};
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(RpcStreamTest, AnswersEveryMessageOfAStream) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer payload;
    for (const char* word : {"one", "two", "three"}) {
        payload.clear();
        payload.append(std::string_view(word));
        ASSERT_TRUE(stream.send(payload.view()).has_value());
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
        ASSERT_TRUE(next.value());
        EXPECT_EQ(view_of(answer), std::string("echo:") + word);
    }

    // Half closing lets the handler fall out of its loop, and the END it writes is what
    // tells the caller the stream is over rather than merely quiet.
    ASSERT_TRUE(stream.finish().has_value());
    Buffer answer;
    const Expected<bool> end = stream.recv(answer);
    ASSERT_TRUE(end.has_value()) << std::string(tinyrpc::to_string(end.error()));
    EXPECT_FALSE(end.value());
    // The handler writes END and only then records that it left its loop, so the frame can be
    // in hand while the counter still reads zero. Wait for that hand-off rather than reading
    // the counter at the instant END lands; the deadline matches the one the channel uses.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (echo_.finished() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(echo_.finished(), 1);
}

TEST_F(RpcStreamTest, PublishesStreamMetricsAndAuditWhenTheStreamEnds) {
    tinyrpc::metrics::Registry registry;
    std::mutex records_mutex;
    std::vector<tinyrpc::audit::Record> records;
    server_->set_metrics(&registry);
    server_->set_stream_audit_sink(
        [&records, &records_mutex](const tinyrpc::audit::Record& record) {
            std::lock_guard<std::mutex> lock(records_mutex);
            records.push_back(record);
        });

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());
    Buffer payload;
    payload.append(std::string_view("one"));
    ASSERT_TRUE(stream.send(payload.view()).has_value());
    Buffer answer;
    ASSERT_TRUE(stream.recv(answer).has_value());
    ASSERT_TRUE(stream.finish().has_value());
    ASSERT_TRUE(stream.recv(answer).has_value());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (std::chrono::steady_clock::now() < deadline) {
        bool recorded = false;
        {
            std::lock_guard<std::mutex> lock(records_mutex);
            recorded = !records.empty();
        }
        if (recorded && echo_.finished() == 1) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server_->set_metrics(nullptr);
    const std::string rendered = registry.render();
    std::vector<tinyrpc::audit::Record> observed;
    {
        std::lock_guard<std::mutex> lock(records_mutex);
        observed = records;
    }
    server_->set_stream_audit_sink(tinyrpc::audit::Sink{});
    ASSERT_EQ(observed.size(), 1U);
    EXPECT_EQ(observed[0].service, "Echo");
    EXPECT_EQ(observed[0].method, "Chat");
    EXPECT_EQ(observed[0].outcome, ErrorCode::OK);
    EXPECT_NE(observed[0].detail.find("msgs_in=1"), std::string::npos);
    EXPECT_NE(observed[0].detail.find("msgs_out=1"), std::string::npos);
    const std::string endpoint = "127.0.0.1:" + std::to_string(port());
    EXPECT_NE(rendered.find("tinyrpc_rpc_active_streams{endpoint=\"" + endpoint + "\"} 0"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_stream_seconds_count{endpoint=\"" + endpoint + "\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_stream_messages_total{direction=\"in\",method=\"Chat\","
                            "service=\"Echo\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_stream_messages_total{direction=\"out\",method=\"Chat\","
                            "service=\"Echo\"} 1"),
              std::string::npos);
}

TEST_F(RpcStreamTest, SendsTheStartPayloadAsTheFirstMessage) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Buffer first;
    first.append(std::string_view("hello"));
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat", first.view());
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
    ASSERT_TRUE(next.value());
    EXPECT_EQ(view_of(answer), "echo:hello");
}

TEST_F(RpcStreamTest, KeepsTwoStreamsOnOneConnectionApart) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened_first = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_first.has_value());
    RpcChannel::Stream first = std::move(opened_first.value());
    Expected<RpcChannel::Stream> opened_second = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_second.has_value());
    RpcChannel::Stream second = std::move(opened_second.value());

    Buffer payload;
    payload.append(std::string_view("a"));
    ASSERT_TRUE(first.send(payload.view()).has_value());
    payload.clear();
    payload.append(std::string_view("b"));
    ASSERT_TRUE(second.send(payload.view()).has_value());

    // The answers come back in the order they were asked for, but each on its own stream:
    // the id on every frame is what keeps them apart.
    Buffer answer;
    ASSERT_TRUE(first.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:a");
    answer.clear();
    ASSERT_TRUE(second.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:b");

    // One stream ending leaves the other open.
    ASSERT_TRUE(first.finish().has_value());
    ASSERT_TRUE(first.recv(answer).has_value());
    payload.clear();
    payload.append(std::string_view("c"));
    ASSERT_TRUE(second.send(payload.view()).has_value());
    answer.clear();
    ASSERT_TRUE(second.recv(answer).value());
    EXPECT_EQ(view_of(answer), "echo:c");
}

TEST_F(RpcStreamTest, DeliversTheMessagesAHandlerWroteBeforeItFailed) {
    const Expected<void> registered =
        server_->register_stream_service("Burst", [](RpcServer::ServerStream stream) {
            for (const char* chunk : {"1", "2", "3"}) {
                Buffer payload;
                payload.append(std::string_view(chunk));
                if (!stream.send(payload.view())) {
                    return;
                }
            }
            (void)stream.fail(ErrorCode::OVERLOADED);
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Burst", "Read");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    // Everything the handler wrote arrives before the verdict: the END frame is written
    // after those messages on the same socket, so the order on the wire is the order the
    // caller reads.
    for (const char* expected : {"1", "2", "3"}) {
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
        ASSERT_TRUE(next.value());
        EXPECT_EQ(view_of(answer), expected);
    }
    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::OVERLOADED);
}

TEST_F(RpcStreamTest, EndsTheStreamWhenTheHandlerReturns) {
    const Expected<void> registered =
        server_->register_stream_service("Once", [](RpcServer::ServerStream stream) {
            Buffer payload;
            payload.append(std::string_view("only"));
            (void)stream.send(payload.view());
            // Returning without finish() ends the stream with OK: a generator that produced
            // all it had is a completed stream, not a broken one.
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Once", "Read");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    ASSERT_TRUE(stream.recv(answer).value());
    EXPECT_EQ(view_of(answer), "only");
    answer.clear();
    const Expected<bool> end = stream.recv(answer);
    ASSERT_TRUE(end.has_value()) << std::string(tinyrpc::to_string(end.error()));
    EXPECT_FALSE(end.value());
}

TEST_F(RpcStreamTest, ReportsAStreamServiceThatIsNotRegistered) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Missing", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::SERVICE_NOT_FOUND);
}

TEST_F(RpcStreamTest, RefusesAUnaryServiceAsAStream) {
    const Expected<void> registered = server_->register_service(
        "Plain", [](std::string_view, BufferView) -> Expected<Buffer> { return Buffer{}; });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Plain", "Call");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::METHOD_NOT_FOUND);
}

TEST_F(RpcStreamTest, WakesTheHandlerWhenTheCallerCancels) {
    const Expected<void> registered =
        server_->register_stream_service("Waiting", [this](RpcServer::ServerStream stream) {
            Buffer incoming;
            const Expected<bool> next = stream.recv(incoming);
            observed_.store(next.has_value() ? ErrorCode::OK : next.error());
            (void)stream.fail(next.has_value() ? ErrorCode::INTERNAL_ERROR : next.error());
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Waiting", "Hold");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());
    stream.cancel();

    // The cancel travels as a frame, so the handler notices it on its own thread; the test
    // waits for it rather than assuming an order.
    for (int attempt = 0; attempt < 200 && observed_.load() == ErrorCode::OK; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(observed_.load(), ErrorCode::RPC_CANCELLED);
}

TEST_F(RpcStreamTest, RefusesEveryOperationOnASettledStream) {
    // A handler that ends the call and then keeps using the stream. Settlement already dropped
    // the reactor that settled it, so a recv() that waited on that reactor again would park
    // forever and a send() would post into one its owner may since have destroyed. Every
    // operation on a settled stream therefore answers the same thing, whatever it asked for.
    struct Report {
        std::atomic<ErrorCode> first{ErrorCode::OK};
        std::atomic<ErrorCode> late_recv{ErrorCode::OK};
        std::atomic<ErrorCode> late_send{ErrorCode::OK};
        std::atomic<ErrorCode> late_finish{ErrorCode::OK};
        std::atomic<int> done{0};
    };
    const std::shared_ptr<Report> report = std::make_shared<Report>();
    const Expected<void> registered =
        server_->register_stream_service("Sealed", [report](RpcServer::ServerStream stream) {
            Buffer incoming;
            const Expected<bool> first = stream.recv(incoming);
            report->first.store(first.has_value() ? ErrorCode::OK : first.error());
            (void)stream.finish();
            Buffer again;
            const Expected<bool> late_recv = stream.recv(again);
            report->late_recv.store(late_recv.has_value() ? ErrorCode::OK : late_recv.error());
            BufferView answer("late");
            const Expected<void> late_send = stream.send(answer);
            report->late_send.store(late_send.has_value() ? ErrorCode::OK : late_send.error());
            const Expected<void> late_finish = stream.finish();
            report->late_finish.store(late_finish.has_value() ? ErrorCode::OK
                                                              : late_finish.error());
            report->done.store(1, std::memory_order_release);
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Sealed", "Once");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());
    BufferView payload("hello");
    ASSERT_TRUE(stream.send(payload).has_value());

    for (int attempt = 0; attempt < 200 && report->done.load(std::memory_order_acquire) == 0;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(report->done.load(std::memory_order_acquire), 1);
    EXPECT_EQ(report->first.load(std::memory_order_acquire), ErrorCode::OK);
    EXPECT_EQ(report->late_recv.load(std::memory_order_acquire), ErrorCode::RPC_CANCELLED);
    EXPECT_EQ(report->late_send.load(std::memory_order_acquire), ErrorCode::RPC_CANCELLED);
    EXPECT_EQ(report->late_finish.load(std::memory_order_acquire), ErrorCode::RPC_CANCELLED);
}

TEST_F(RpcStreamTest, StopsTheCallerAtItsDeadline) {
    const Expected<void> registered =
        server_->register_stream_service("Quiet", [](RpcServer::ServerStream stream) {
            Buffer incoming;
            (void)stream.recv(incoming);
            (void)stream.finish();
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 2000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Quiet", "Hold", BufferView{}, 200);
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::DEADLINE_EXCEEDED);
}

TEST_F(RpcStreamTest, CapsTheStreamsOneConnectionMayHold) {
    const Expected<void> registered =
        server_->register_stream_service("Held", [](RpcServer::ServerStream stream) {
            Buffer incoming;
            (void)stream.recv(incoming);
            (void)stream.finish();
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    std::vector<RpcChannel::Stream> open;
    for (std::size_t index = 0; index < tinyrpc::RPC_STREAM_MAX_PER_CONNECTION; ++index) {
        Expected<RpcChannel::Stream> opened = channel.open_stream("Held", "Hold");
        ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
        open.push_back(std::move(opened.value()));
    }
    const Expected<RpcChannel::Stream> refused = channel.open_stream("Held", "Hold");
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::OVERLOADED);
}

#if defined(TINYRPC_TEST_COMPRESSION)
// Compression on the stream path: the same agreement the unary calls make, applied to
// messages travelling both ways. Counting the calls is what proves the frames really
// carried squeezed bytes, because a payload that arrives intact only proves both sides
// agree on the format.
class CountingCompressor final : public tinyrpc::codec::Compressor {
public:
    explicit CountingCompressor(const std::shared_ptr<const tinyrpc::codec::Compressor>& inner)
        : inner_(inner) {}

    Expected<void> compress(BufferView input, Buffer& output) const override {
        squeezed_.fetch_add(1);
        return inner_->compress(input, output);
    }

    Expected<void> decompress(BufferView input, std::size_t bound, Buffer& output) const override {
        expanded_.fetch_add(1);
        return inner_->decompress(input, bound, output);
    }

    std::optional<std::size_t> declared_size(BufferView input) const noexcept override {
        return inner_->declared_size(input);
    }

    std::uint32_t feature() const noexcept override { return inner_->feature(); }

    std::string_view suffix() const noexcept override { return inner_->suffix(); }

    std::size_t squeezed() const { return squeezed_.load(); }
    std::size_t expanded() const { return expanded_.load(); }

private:
    std::shared_ptr<const tinyrpc::codec::Compressor> inner_;
    // The interface is const, and the counters are read after the calls return, so they
    // are mutable on purpose.
    mutable std::atomic<std::size_t> squeezed_{0};
    mutable std::atomic<std::size_t> expanded_{0};
};

class StreamCompressionTest : public ::testing::Test {
protected:
    void Start(std::shared_ptr<const tinyrpc::codec::Compressor> compressor) {
        RpcServer::Options options;
        // A stream handler blocks between messages, so it needs a worker of its own.
        options.worker_count = 2;
        options.compressor = std::move(compressor);
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        echo_.attach(*server_);
        ASSERT_TRUE(echo_.registered());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    std::uint16_t port() const { return server_->port(); }

    EchoStreamService echo_;
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(StreamCompressionTest, MessagesTravelCompressedBothWays) {
    const auto server_spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    Start(server_spy);

    RpcChannel channel("127.0.0.1", port(), 5000);
    const auto client_spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    channel.set_compressor(client_spy);

    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    // The bit is part of the negotiation that opens the connection, so this reads true only
    // once the stream is open.
    ASSERT_TRUE(channel.compression_active());

    // Big enough to be worth squeezing, and repetitive so that it really is smaller on the
    // wire than off it.
    const std::string unit(8 * 1024, 'k');
    for (std::size_t index = 0; index < 3; ++index) {
        Buffer payload;
        payload.append(unit);
        ASSERT_TRUE(stream.send(payload.view()).has_value());
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
        ASSERT_TRUE(next.value());
        EXPECT_EQ(view_of(answer), std::string("echo:") + unit);
    }
    ASSERT_TRUE(stream.finish().has_value());

    // Both sides squeezed what they wrote and expanded what they read, in both directions.
    EXPECT_GE(client_spy->squeezed(), 3U);
    EXPECT_GE(server_spy->expanded(), 3U);
    EXPECT_GE(server_spy->squeezed(), 3U);
    EXPECT_GE(client_spy->expanded(), 3U);
}

TEST_F(StreamCompressionTest, StaysPlainWhenTheServerHasNoCompressor) {
    Start(nullptr);

    RpcChannel channel("127.0.0.1", port(), 5000);
    const auto client_spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    channel.set_compressor(client_spy);

    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    // The server advertised no feature bit, so nothing may travel compressed: the flag is
    // a promise both sides made, not a local optimization.
    ASSERT_FALSE(channel.compression_active());

    Buffer payload;
    payload.append(std::string(8 * 1024, 'k'));
    ASSERT_TRUE(stream.send(payload.view()).has_value());
    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next.value());
    EXPECT_EQ(answer.view().size(), 8U * 1024 + 5U);
    EXPECT_EQ(client_spy->squeezed(), 0U);
    EXPECT_EQ(client_spy->expanded(), 0U);
}

// Compression must not change what the window counts: a sender still pays credit for the
// bytes it wrote rather than for the bytes that survived the compressor. Eight hundred
// kilobytes of repetitive messages therefore still cross a 256 KiB window one grant at a
// time, and a mismatch between the two sides' units would end in a deadline instead.
TEST_F(StreamCompressionTest, CompressionDoesNotChangeWhatTheWindowCounts) {
    const auto server_spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    Start(server_spy);
    const Expected<void> registered =
        server_->register_stream_service("Burst", [](RpcServer::ServerStream stream) {
            const std::string unit(4096, 'y');
            for (std::size_t index = 0; index < 200; ++index) {
                Buffer message;
                message.append(unit);
                if (!stream.send(message.view())) {
                    return;
                }
            }
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 5000);
    const auto client_spy =
        std::make_shared<CountingCompressor>(::tinyrpc::compress::internal::make_zstd_compressor());
    channel.set_compressor(client_spy);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Burst", "Go");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer message;
    ASSERT_TRUE(stream.recv(message).has_value());
    EXPECT_EQ(message.view().size(), 4096U);
    // Not reading for a moment lets the server fill its window and block in send().
    std::this_thread::sleep_for(std::chrono::milliseconds(60));

    std::size_t count = 1;
    std::size_t bytes = message.view().size();
    while (true) {
        const Expected<bool> received = stream.recv(message);
        ASSERT_TRUE(received.has_value()) << std::string(tinyrpc::to_string(received.error()));
        if (!received.value()) {
            break;
        }
        ++count;
        bytes += message.view().size();
    }
    EXPECT_EQ(count, 200U);
    EXPECT_EQ(bytes, 200U * 4096U);
    // Every message still went through the compressor, so this was a compressed run.
    EXPECT_GE(server_spy->squeezed(), 200U);
    stream.cancel();
}

#endif  // defined(TINYRPC_TEST_COMPRESSION)

TEST_F(RpcStreamTest, RefusesMessagesOnceTheStreamIsOver) {
    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    ASSERT_TRUE(stream.finish().has_value());
    Buffer payload;
    payload.append(std::string_view("late"));
    const Expected<void> sent = stream.send(payload.view());
    ASSERT_FALSE(sent.has_value());
    EXPECT_EQ(sent.error(), ErrorCode::INVALID_ARGUMENT);
}

struct StreamAuditCapture {
    std::mutex mutex;
    std::vector<tinyrpc::rpc::AuditRecord> records;

    std::vector<tinyrpc::rpc::AuditRecord> snapshot() {
        std::lock_guard<std::mutex> lock(mutex);
        return records;
    }
};

// A server whose chain has an audit link and, optionally, one outer link that can wrap
// it. The capture runs on worker threads as well as the reactor.
class AuditedStreamServer {
public:
    explicit AuditedStreamServer(tinyrpc::rpc::Interceptor outermost = {}) {
        RpcServer::Options options;
        options.worker_count = 2;
        if (outermost) {
            options.interceptors.add(std::move(outermost));
        }
        capture_ = std::make_shared<StreamAuditCapture>();
        options.interceptors.add(tinyrpc::rpc::make_audit_interceptor(
            [capture = capture_](const tinyrpc::rpc::AuditRecord& record) {
                std::lock_guard<std::mutex> lock(capture->mutex);
                capture->records.push_back(record);
            }));
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        opened_ = reactor_.open().has_value();
    }

    ~AuditedStreamServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    AuditedStreamServer(const AuditedStreamServer&) = delete;
    AuditedStreamServer& operator=(const AuditedStreamServer&) = delete;

    bool start() {
        if (!opened_ || !server_->start("127.0.0.1", 0).has_value()) {
            return false;
        }
        loop_ = std::thread([this] { (void)reactor_.run(); });
        return true;
    }

    RpcServer& server() { return *server_; }

    std::uint16_t port() const { return server_->port(); }

    std::vector<tinyrpc::rpc::AuditRecord> snapshot() { return capture_->snapshot(); }

private:
    std::shared_ptr<StreamAuditCapture> capture_;
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
    bool opened_ = false;
};

class ThrowingAdmissionServer {
public:
    ThrowingAdmissionServer() {
        RpcServer::Options options;
        options.worker_count = 2;
        options.interceptors.add(
            [](tinyrpc::rpc::CallContext&, const tinyrpc::rpc::Next&) -> Expected<Buffer> {
                throw std::runtime_error("stream admission boom");
            });
        server_ = std::make_unique<RpcServer>(reactor_, options);
        registered_ =
            server_
                ->register_stream_service("Echo",
                                          [this](RpcServer::ServerStream stream) {
                                              handled_.store(true, std::memory_order_relaxed);
                                              (void)stream.finish();
                                          })
                .has_value();
        opened_ = reactor_.open().has_value();
        started_ = opened_ && server_->start("127.0.0.1", 0).has_value();
        if (started_) {
            loop_ = std::thread([this] { (void)reactor_.run(); });
        }
    }

    ~ThrowingAdmissionServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    ThrowingAdmissionServer(const ThrowingAdmissionServer&) = delete;
    ThrowingAdmissionServer& operator=(const ThrowingAdmissionServer&) = delete;

    bool ready() const { return registered_ && started_; }

    std::uint16_t port() const { return server_->port(); }

    bool handled() const { return handled_.load(std::memory_order_relaxed); }

private:
    std::atomic<bool> handled_{false};
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
    bool registered_ = false;
    bool opened_ = false;
    bool started_ = false;
};

TEST_F(RpcStreamTest, RefusesAStreamServiceOnAServerWithoutWorkers) {
    RpcServer single(reactor_);
    const Expected<void> registered = single.register_stream_service(
        "Echo", [](RpcServer::ServerStream stream) { (void)stream.finish(); });
    ASSERT_FALSE(registered.has_value());
    EXPECT_EQ(registered.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST_F(RpcStreamTest, ThrowingStreamHandlerBeforeFinishSendsOneInternalErrorEnd) {
    const Expected<void> registered = server_->register_stream_service(
        "Boom", [](RpcServer::ServerStream) { throw std::runtime_error("stream handler boom"); });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Boom", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::INTERNAL_ERROR);
}

TEST_F(RpcStreamTest, ThrowingStreamHandlerAfterFinishSendsNoSecondEnd) {
    const Expected<void> registered =
        server_->register_stream_service("Done", [](RpcServer::ServerStream stream) {
            (void)stream.finish();
            throw std::runtime_error("after finish");
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Done", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
    EXPECT_FALSE(next.value());

    Expected<RpcChannel::Stream> opened_again = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_again.has_value());
    RpcChannel::Stream echo = std::move(opened_again.value());
    ASSERT_TRUE(echo.finish().has_value());
    const Expected<bool> echo_end = echo.recv(answer);
    ASSERT_TRUE(echo_end.has_value());
    EXPECT_FALSE(echo_end.value());
}

TEST_F(RpcStreamTest, ThrowingStreamAdmissionInterceptorEndsWithInternalError) {
    ThrowingAdmissionServer admission_server;
    ASSERT_TRUE(admission_server.ready());

    RpcChannel channel("127.0.0.1", admission_server.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_FALSE(admission_server.handled());
}

TEST_F(RpcStreamTest, AuditRecordsRealTerminalOutcome) {
    AuditedStreamServer audited;
    ASSERT_TRUE(audited.server()
                    .register_stream_service(
                        "Ok", [](RpcServer::ServerStream stream) { (void)stream.finish(); })
                    .has_value());
    ASSERT_TRUE(audited.server()
                    .register_stream_service("Failed",
                                             [](RpcServer::ServerStream stream) {
                                                 (void)stream.fail(ErrorCode::RESOURCE_EXHAUSTED);
                                             })
                    .has_value());
    ASSERT_TRUE(audited.server()
                    .register_stream_service("Boom",
                                             [](RpcServer::ServerStream) {
                                                 throw std::runtime_error("stream audit boom");
                                             })
                    .has_value());
    ASSERT_TRUE(audited.server()
                    .register_stream_service("Cancelled",
                                             [](RpcServer::ServerStream stream) {
                                                 (void)stream.fail(ErrorCode::RPC_CANCELLED);
                                             })
                    .has_value());
    ASSERT_TRUE(audited.start());

    RpcChannel channel("127.0.0.1", audited.port(), 3000);
    for (const char* service : {"Ok", "Failed", "Boom", "Cancelled"}) {
        Expected<RpcChannel::Stream> opened = channel.open_stream(service, "Chat");
        ASSERT_TRUE(opened.has_value())
            << service << ": " << std::string(tinyrpc::to_string(opened.error()));
        RpcChannel::Stream stream = std::move(opened.value());
        Buffer answer;
        const Expected<bool> next = stream.recv(answer);
        if (std::string_view(service) == "Ok") {
            ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
            EXPECT_FALSE(next.value());
        } else {
            EXPECT_FALSE(next.has_value()) << service;
        }
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    std::vector<tinyrpc::rpc::AuditRecord> records;
    while (std::chrono::steady_clock::now() < deadline) {
        records = audited.snapshot();
        if (records.size() >= 4U) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(records.size(), 4U);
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
    EXPECT_EQ(outcome_of("Failed"), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(outcome_of("Boom"), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(outcome_of("Cancelled"), ErrorCode::RPC_CANCELLED);
}

TEST_F(RpcStreamTest, OuterInterceptorThrowAfterNextSendsOneEnd) {
    auto handled = std::make_shared<std::atomic<bool>>(false);
    AuditedStreamServer audited(
        [](tinyrpc::rpc::CallContext& context, const tinyrpc::rpc::Next& next) -> Expected<Buffer> {
            Expected<Buffer> outcome = next();
            if (context.method == "After") {
                throw std::runtime_error("outer stream interceptor after next");
            }
            return outcome;
        });
    ASSERT_TRUE(audited.server()
                    .register_stream_service("Echo",
                                             [handled](RpcServer::ServerStream stream) {
                                                 handled->store(true, std::memory_order_relaxed);
                                                 (void)stream.finish();
                                             })
                    .has_value());
    ASSERT_TRUE(audited.start());

    RpcChannel channel("127.0.0.1", audited.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Echo", "After");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::INTERNAL_ERROR);
    EXPECT_FALSE(handled->load(std::memory_order_relaxed));

    Expected<RpcChannel::Stream> opened_ok = channel.open_stream("Echo", "Ok");
    ASSERT_TRUE(opened_ok.has_value()) << std::string(tinyrpc::to_string(opened_ok.error()));
    RpcChannel::Stream ok_stream = std::move(opened_ok.value());
    const Expected<bool> end = ok_stream.recv(answer);
    ASSERT_TRUE(end.has_value()) << std::string(tinyrpc::to_string(end.error()));
    EXPECT_FALSE(end.value());
    EXPECT_TRUE(handled->load(std::memory_order_relaxed));

    const std::vector<tinyrpc::rpc::AuditRecord> records = audited.snapshot();
    ASSERT_EQ(records.size(), 2U);
    auto outcome_of = [&records](const char* method) {
        int count = 0;
        ErrorCode outcome = ErrorCode::OK;
        for (const tinyrpc::rpc::AuditRecord& record : records) {
            if (record.method == method) {
                ++count;
                outcome = record.outcome;
            }
        }
        EXPECT_EQ(count, 1) << method;
        return outcome;
    };
    EXPECT_EQ(outcome_of("After"), ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(outcome_of("Ok"), ErrorCode::OK);
}

TEST_F(RpcStreamTest, LimitLinkHoldsSlotUntilStreamEnds) {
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
                    .register_stream_service("Held",
                                             [started, release](RpcServer::ServerStream stream) {
                                                 started->store(true, std::memory_order_release);
                                                 while (!release->load(std::memory_order_acquire)) {
                                                     std::this_thread::sleep_for(
                                                         std::chrono::milliseconds(1));
                                                 }
                                                 (void)stream.finish();
                                             })
                    .has_value());
    ASSERT_TRUE(server.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    RpcChannel channel("127.0.0.1", server.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Held", "Hold");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream held = std::move(opened.value());
    for (int attempt = 0; attempt < 5000 && !started->load(std::memory_order_acquire); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(started->load(std::memory_order_acquire));
    EXPECT_EQ(limiter->in_flight("Held/Hold"), 1U);

    Expected<RpcChannel::Stream> refused_open = channel.open_stream("Held", "Hold");
    ASSERT_TRUE(refused_open.has_value()) << std::string(tinyrpc::to_string(refused_open.error()));
    RpcChannel::Stream refused_stream = std::move(refused_open.value());
    Buffer answer;
    const Expected<bool> refused = refused_stream.recv(answer);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(limiter->in_flight("Held/Hold"), 1U);

    release->store(true, std::memory_order_release);
    const Expected<bool> first_end = held.recv(answer);
    ASSERT_TRUE(first_end.has_value()) << std::string(tinyrpc::to_string(first_end.error()));
    EXPECT_FALSE(first_end.value());
    EXPECT_EQ(limiter->in_flight("Held/Hold"), 0U);

    Expected<RpcChannel::Stream> reopened = channel.open_stream("Held", "Hold");
    ASSERT_TRUE(reopened.has_value()) << std::string(tinyrpc::to_string(reopened.error()));
    RpcChannel::Stream second = std::move(reopened.value());
    const Expected<bool> second_end = second.recv(answer);
    ASSERT_TRUE(second_end.has_value()) << std::string(tinyrpc::to_string(second_end.error()));
    EXPECT_FALSE(second_end.value());
    EXPECT_EQ(limiter->in_flight("Held/Hold"), 0U);

    reactor.stop();
    loop.join();
    server.stop();
}

TEST_F(RpcStreamTest, ThrowingStreamHandlerStillPublishesMetricsAndForgetsStream) {
    tinyrpc::metrics::Registry registry;
    std::mutex records_mutex;
    std::vector<tinyrpc::audit::Record> records;
    server_->set_metrics(&registry);
    server_->set_stream_audit_sink(
        [&records, &records_mutex](const tinyrpc::audit::Record& record) {
            std::lock_guard<std::mutex> lock(records_mutex);
            records.push_back(record);
        });
    const Expected<void> registered =
        server_->register_stream_service("Boom", [](RpcServer::ServerStream stream) {
            Buffer payload;
            payload.append(std::string_view("partial"));
            (void)stream.send(payload.view());
            throw std::runtime_error("stream handler boom");
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Boom", "Chat");
    ASSERT_TRUE(opened.has_value());
    RpcChannel::Stream stream = std::move(opened.value());
    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
    ASSERT_TRUE(next.value());
    EXPECT_EQ(view_of(answer), "partial");
    answer.clear();
    const Expected<bool> end = stream.recv(answer);
    ASSERT_FALSE(end.has_value());
    EXPECT_EQ(end.error(), ErrorCode::INTERNAL_ERROR);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (std::chrono::steady_clock::now() < deadline) {
        bool recorded = false;
        {
            std::lock_guard<std::mutex> lock(records_mutex);
            recorded = !records.empty();
        }
        if (recorded) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    server_->set_metrics(nullptr);
    const std::string rendered = registry.render();
    std::vector<tinyrpc::audit::Record> observed;
    {
        std::lock_guard<std::mutex> lock(records_mutex);
        observed = records;
    }
    server_->set_stream_audit_sink(tinyrpc::audit::Sink{});
    ASSERT_EQ(observed.size(), 1U);
    EXPECT_EQ(observed[0].service, "Boom");
    EXPECT_EQ(observed[0].method, "Chat");
    EXPECT_EQ(observed[0].outcome, ErrorCode::INTERNAL_ERROR);
    const std::string endpoint = "127.0.0.1:" + std::to_string(port());
    EXPECT_NE(rendered.find("tinyrpc_rpc_active_streams{endpoint=\"" + endpoint + "\"} 0"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_stream_seconds_count{endpoint=\"" + endpoint + "\"} 1"),
              std::string::npos);
    EXPECT_NE(rendered.find("tinyrpc_rpc_stream_messages_total{direction=\"out\",method=\"Chat\","
                            "service=\"Boom\"} 1"),
              std::string::npos);

    Expected<RpcChannel::Stream> opened_again = channel.open_stream("Echo", "Chat");
    ASSERT_TRUE(opened_again.has_value());
    RpcChannel::Stream another = std::move(opened_again.value());
    ASSERT_TRUE(another.finish().has_value());
    answer.clear();
    const Expected<bool> another_end = another.recv(answer);
    ASSERT_TRUE(another_end.has_value());
    EXPECT_FALSE(another_end.value());
}

// A server whose stream service parks until something ends it, with a single slot limiter
// attached. The limiter is what makes the settlement of a stream visible from outside: the
// slot is held by a completion hook, and a stream that ends through a cancel, a deadline or
// a close has to give it back even though its handler may still be running.
class ParkedStreamServer {
public:
    ParkedStreamServer() : limiter_(std::make_shared<tinyrpc::rpc::ConcurrencyLimiter>(1)) {
        RpcServer::Options options;
        // The handler parks, so it needs a worker that is not the one serving the wheel.
        options.worker_count = 2;
        options.interceptors.add(tinyrpc::rpc::make_limit_interceptor(limiter_));
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
    }

    ParkedStreamServer(const ParkedStreamServer&) = delete;
    ParkedStreamServer& operator=(const ParkedStreamServer&) = delete;

    ~ParkedStreamServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    bool start() {
        const Expected<void> registered =
            server_->register_stream_service("Parked", [this](RpcServer::ServerStream stream) {
                parked_.store(true, std::memory_order_release);
                Buffer incoming;
                const Expected<bool> next = stream.recv(incoming);
                saw_.store(next.has_value() ? ErrorCode::OK : next.error(),
                           std::memory_order_release);
                (void)stream.fail(next.has_value() ? ErrorCode::OK : next.error());
            });
        if (!registered.has_value() || !reactor_.open().has_value() ||
            !server_->start("127.0.0.1", 0).has_value()) {
            return false;
        }
        loop_ = std::thread([this] { (void)reactor_.run(); });
        return true;
    }

    RpcServer& server() { return *server_; }
    std::uint16_t port() const { return server_->port(); }
    unsigned in_flight(const std::string& key = "Parked/Hold") const {
        return limiter_->in_flight(key);
    }

private:
    std::shared_ptr<tinyrpc::rpc::ConcurrencyLimiter> limiter_;
    std::atomic<bool> parked_{false};
    std::atomic<ErrorCode> saw_{ErrorCode::OK};
    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

template <typename Predicate>
bool wait_until(Predicate predicate, int attempts = 3000) {
    for (int attempt = 0; attempt < attempts; ++attempt) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

TEST_F(RpcStreamTest, ReleasesTheLimiterSlotWhenTheCallerCancels) {
    ParkedStreamServer parked;
    ASSERT_TRUE(parked.start());

    RpcChannel channel("127.0.0.1", parked.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Parked", "Hold");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    ASSERT_TRUE(wait_until([&parked] { return parked.in_flight() == 1U; }));

    stream.cancel();
    // The slot belongs to the stream, not to the handler: once the peer cancelled, the
    // capacity is free again even though the handler is still parked on its own thread.
    EXPECT_TRUE(wait_until([&parked] { return parked.in_flight() == 0U; }));
}

TEST_F(RpcStreamTest, ReleasesTheLimiterSlotWhenTheDeadlineExpires) {
    ParkedStreamServer parked;
    ASSERT_TRUE(parked.start());

    RpcChannel channel("127.0.0.1", parked.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Parked", "Hold", BufferView{}, 150);
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    ASSERT_TRUE(wait_until([&parked] { return parked.in_flight() == 1U; }));

    Buffer answer;
    const Expected<bool> next = stream.recv(answer);
    ASSERT_FALSE(next.has_value());
    EXPECT_EQ(next.error(), ErrorCode::DEADLINE_EXCEEDED);
    EXPECT_TRUE(wait_until([&parked] { return parked.in_flight() == 0U; }));
}

TEST_F(RpcStreamTest, ReleasesTheLimiterSlotWhenTheConnectionCloses) {
    ParkedStreamServer parked;
    ASSERT_TRUE(parked.start());

    {
        RpcChannel channel("127.0.0.1", parked.port(), 3000);
        Expected<RpcChannel::Stream> opened = channel.open_stream("Parked", "Hold");
        ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
        RpcChannel::Stream stream = std::move(opened.value());
        ASSERT_TRUE(wait_until([&parked] { return parked.in_flight() == 1U; }));
    }
    // The channel is gone, so the peer has no way left to end the stream: the close hook is
    // the exit, and it owes the slot back the same way a handler's END does.
    EXPECT_TRUE(wait_until([&parked] { return parked.in_flight() == 0U; }));
}

TEST_F(RpcStreamTest, SettlesAStreamOnceWhenItsHandlerKeepsRunning) {
    ParkedStreamServer parked;
    std::mutex records_mutex;
    std::vector<tinyrpc::audit::Record> records;
    parked.server().set_stream_audit_sink(
        [&records, &records_mutex](const tinyrpc::audit::Record& record) {
            std::lock_guard<std::mutex> lock(records_mutex);
            records.push_back(record);
        });
    ASSERT_TRUE(parked.start());
    const Expected<void> registered =
        parked.server().register_stream_service("Stubborn", [](RpcServer::ServerStream stream) {
            Buffer incoming;
            (void)stream.recv(incoming);
            // The handler ignores the wake up and keeps writing into a stream that is over.
            // Every write is refused, and none of them may account for the stream again.
            for (int attempt = 0; attempt < 20; ++attempt) {
                Buffer payload;
                payload.append(std::string_view("late"));
                (void)stream.send(payload.view());
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            (void)stream.finish();
        });
    ASSERT_TRUE(registered.has_value());

    RpcChannel channel("127.0.0.1", parked.port(), 3000);
    Expected<RpcChannel::Stream> opened = channel.open_stream("Stubborn", "Hold");
    ASSERT_TRUE(opened.has_value()) << std::string(tinyrpc::to_string(opened.error()));
    RpcChannel::Stream stream = std::move(opened.value());
    ASSERT_TRUE(wait_until([&parked] { return parked.in_flight("Stubborn/Hold") == 1U; }));

    stream.cancel();
    EXPECT_TRUE(wait_until([&parked] { return parked.in_flight("Stubborn/Hold") == 0U; }));
    // Long enough for the handler to run out its loop and return, which is where the second
    // END would land.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::vector<tinyrpc::audit::Record> observed;
    {
        std::lock_guard<std::mutex> lock(records_mutex);
        observed = records;
    }
    parked.server().set_stream_audit_sink(tinyrpc::audit::Sink{});
    ASSERT_EQ(observed.size(), 1U);
    EXPECT_EQ(observed[0].service, "Stubborn");
    EXPECT_EQ(observed[0].method, "Hold");
    EXPECT_EQ(observed[0].outcome, ErrorCode::RPC_CANCELLED);
}

}  // namespace
