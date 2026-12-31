#include "tinyrpc/net/connection.hpp"
#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>  // IWYU pragma: keep
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "scripted_transport.hpp"

namespace {

using tinyrpc::codec::Frame;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;

template <typename Predicate>
bool wait_for(Predicate predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

bool send_all(int fd, tinyrpc::BufferView data) {
    std::size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (offset < data.size() && std::chrono::steady_clock::now() < deadline) {
        const ssize_t sent = tinyrpc::test::send_bytes(
            fd, data.data() + offset, data.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (sent < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return offset == data.size();
}

// Owns the decoded strings so the frame survives the read buffer.
struct ReceivedFrame {
    FrameHeader header;
    std::string service_name;
    std::string method_name;
    std::string payload;
};

// Reads until one complete frame is decoded or the deadline passes.
bool receive_frame(int fd, ReceivedFrame& out) {
    tinyrpc::Buffer incoming;
    std::uint8_t chunk[1024];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto decoded = tinyrpc::codec::decode_frame(incoming.view());
        if (decoded.has_value()) {
            out.header = decoded->header;
            out.service_name = std::string(decoded->service_name.as_string_view());
            out.method_name = std::string(decoded->method_name.as_string_view());
            out.payload = std::string(decoded->payload.as_string_view());
            return true;
        }
        if (decoded.error() != tinyrpc::ErrorCode::TRUNCATED) {
            return false;
        }
        const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
        if (received > 0) {
            incoming.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        return false;
    }
    return false;
}

tinyrpc::Buffer encode_request(std::uint64_t request_id, std::string_view payload) {
    tinyrpc::Buffer encoded;
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    const auto result =
        tinyrpc::codec::encode_frame(header, "echo", "say", tinyrpc::BufferView(payload), encoded);
    EXPECT_TRUE(result.has_value());
    return encoded;
}

tinyrpc::Connection::FrameHandler echo_handler() {
    return [](tinyrpc::Connection& connection, const Frame& frame) {
        if (frame.header.type != MessageType::UNARY_REQUEST) {
            return true;
        }
        FrameHeader header;
        header.type = MessageType::UNARY_RESPONSE;
        header.request_id = frame.header.request_id;
        header.status = RpcStatus::OK;
        return connection.send_frame(header, frame.service_name, frame.method_name, frame.payload)
            .has_value();
    };
}

struct ServerHarness {
    tinyrpc::DefaultReactor reactor;
    tinyrpc::ConnectionManager manager;
    std::thread loop;

    explicit ServerHarness(tinyrpc::ConnectionManager::Options options)
        : manager(reactor, echo_handler(), options) {}

    ~ServerHarness() {
        if (loop.joinable()) {
            reactor.stop();
            loop.join();
        }
        manager.stop();
    }

    void run() {
        loop = std::thread([this] { (void)reactor.run(); });
    }
};

TEST(ConnectionTest, EchoesFramesBack) {
    ServerHarness server({16, 5000, 50});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    ASSERT_NE(server.manager.port(), 0);
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());

    tinyrpc::Buffer request = encode_request(7, "payload-bytes");
    ASSERT_TRUE(send_all(client->get(), request.view()));

    ReceivedFrame reply;
    ASSERT_TRUE(receive_frame(client->get(), reply));
    EXPECT_EQ(reply.header.type, MessageType::UNARY_RESPONSE);
    EXPECT_EQ(reply.header.request_id, 7U);
    EXPECT_EQ(reply.service_name, "echo");
    EXPECT_EQ(reply.method_name, "say");
    EXPECT_EQ(reply.payload, "payload-bytes");

    EXPECT_TRUE(wait_for([&server] { return server.manager.accepted_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.rejected_count(), 0U);
}

// The transport factory is the seam an encrypted stream will plug into, so the
// plain path has to go through it too: one factory call per accepted peer, and the
// bytes still echo correctly through the transport it returned.
TEST(ConnectionTest, UsesTheConfiguredTransportFactory) {
    std::atomic<int> built{0};
    tinyrpc::ConnectionManager::Options options{16, 5000, 50};
    options.transport_factory = [&built](tinyrpc::FdGuard socket) {
        built.fetch_add(1);
        return std::make_unique<tinyrpc::PlainTransport>(std::move(socket));
    };
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    tinyrpc::Buffer request = encode_request(9, "through-the-transport");
    ASSERT_TRUE(send_all(client->get(), request.view()));

    ReceivedFrame reply;
    ASSERT_TRUE(receive_frame(client->get(), reply));
    EXPECT_EQ(reply.payload, "through-the-transport");
    EXPECT_EQ(built.load(), 1);
}

// A factory that cannot build a stream rejects the peer instead of handing the
// connection a dead descriptor.
TEST(ConnectionTest, RejectsAPeerWhenTheFactoryReturnsNothing) {
    tinyrpc::ConnectionManager::Options options{16, 5000, 50};
    options.transport_factory = [](tinyrpc::FdGuard) {
        return std::unique_ptr<tinyrpc::Transport>();
    };
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    EXPECT_TRUE(wait_for([&server] { return server.manager.rejected_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.accepted_count(), 0U);
}

TEST(ConnectionTest, ClosesOnMalformedFrame) {
    ServerHarness server({16, 5000, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());

    std::vector<std::uint8_t> garbage(tinyrpc::RPC_FRAME_HEADER_SIZE, 0x5A);
    ASSERT_TRUE(send_all(client->get(), tinyrpc::BufferView(garbage.data(), garbage.size())));

    EXPECT_TRUE(wait_for([&server] { return server.manager.connection_count() == 0; },
                         std::chrono::seconds(2)));
}

TEST(ConnectionTest, EnforcesConnectionLimit) {
    ServerHarness server({2, 5000, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto first = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    auto second = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.accepted_count() == 2; },
                         std::chrono::seconds(2)));

    auto third = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(third.has_value());
    EXPECT_TRUE(wait_for([&server] { return server.manager.rejected_count() == 1; },
                         std::chrono::seconds(2)));
    EXPECT_EQ(server.manager.connection_count(), 2U);
}

TEST(ConnectionTest, EvictsIdleConnections) {
    ServerHarness server({16, 80, 20});
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.connection_count() == 1; },
                         std::chrono::seconds(2)));

    EXPECT_TRUE(wait_for([&server] { return server.manager.connection_count() == 0; },
                         std::chrono::seconds(3)));
    EXPECT_EQ(server.manager.idle_closed_count(), 1U);
}

// A record layer that has not finished its handshake defeats the idle deadline: every byte
// of a half written ClientHello refreshes it, so a peer that sends a byte a minute is never
// idle. The pre handshake deadline is armed once, at accept, and nothing the peer sends moves
// it.
TEST(ConnectionTest, ClosesAHandshakeThatOutlivesItsDeadline) {
    tinyrpc::ConnectionManager::Options options;
    // Long enough that only the handshake deadline can explain a close.
    options.idle_timeout_ms = 60'000;
    options.tick_ms = 10;
    options.handshake_timeout_ms = 60;
    options.transport_factory = [](tinyrpc::FdGuard socket) -> std::unique_ptr<tinyrpc::Transport> {
        auto transport = std::make_unique<tinyrpc::test::ScriptedTransport>();
        transport->set_fd(socket.release());
        transport->set_plaintext_ready(false);
        return transport;
    };
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.connection_count() == 1; },
                         std::chrono::seconds(2)));

    EXPECT_TRUE(wait_for([&server] { return server.manager.connection_count() == 0; },
                         std::chrono::seconds(3)));
    EXPECT_EQ(server.manager.handshake_timeout_closed_count(), 1U);
    EXPECT_EQ(server.manager.idle_closed_count(), 0U);
}

// A plain connection hands plaintext over the moment it is built, so the deadline is never
// armed for it: the same short value costs a healthy peer nothing.
TEST(ConnectionTest, LeavesAReadyTransportAlone) {
    tinyrpc::ConnectionManager::Options options;
    options.idle_timeout_ms = 60'000;
    options.tick_ms = 10;
    options.handshake_timeout_ms = 20;
    ServerHarness server(options);
    ASSERT_TRUE(server.reactor.open().has_value());
    ASSERT_TRUE(server.manager.start("127.0.0.1", 0).has_value());
    server.run();

    auto client = tinyrpc::connect_tcp("127.0.0.1", server.manager.port());
    ASSERT_TRUE(client.has_value());
    ASSERT_TRUE(wait_for([&server] { return server.manager.connection_count() == 1; },
                         std::chrono::seconds(2)));

    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    tinyrpc::Buffer request = encode_request(11, "still-here");
    ASSERT_TRUE(send_all(client->get(), request.view()));
    ReceivedFrame reply;
    ASSERT_TRUE(receive_frame(client->get(), reply));
    EXPECT_EQ(reply.header.request_id, 11U);
    EXPECT_EQ(reply.payload, "still-here");
    EXPECT_EQ(server.manager.handshake_timeout_closed_count(), 0U);
    EXPECT_EQ(server.manager.connection_count(), 1U);
}

// A handler that keeps requests outstanding fills the per connection window. At
// the cap the connection stops reading: the peer is pushed back by TCP instead
// of queueing unbounded work, and one answer at a time releases one slot and one
// more buffered frame.
TEST(ConnectionTest, SuspendsReadsWhenTheInflightWindowIsFull) {
    static constexpr std::size_t INFLIGHT_WINDOW = tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION;
    std::atomic<std::size_t> handled{0};
    std::atomic<std::uint64_t> connection_id{0};

    tinyrpc::DefaultReactor reactor;
    tinyrpc::ConnectionManager manager(
        reactor,
        [&handled, &connection_id](tinyrpc::Connection& connection, const Frame& frame) {
            if (frame.header.type != MessageType::UNARY_REQUEST) {
                return true;
            }
            // Stands in for an async dispatch: the request stays outstanding until
            // the test answers it through the manager.
            connection.note_request_started(frame.header.request_id, frame.payload.size());
            connection_id.store(connection.id());
            handled.fetch_add(1);
            return true;
        },
        {16, 5000, 50});
    ASSERT_TRUE(reactor.open().has_value());
    ASSERT_TRUE(manager.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    auto client = tinyrpc::connect_tcp("127.0.0.1", manager.port());
    ASSERT_TRUE(client.has_value());

    tinyrpc::Buffer burst;
    for (std::uint64_t id = 1; id <= INFLIGHT_WINDOW + 3; ++id) {
        burst.append(encode_request(id, "x").view());
    }
    ASSERT_TRUE(send_all(client->get(), burst.view()));

    ASSERT_TRUE(wait_for([&handled] { return handled.load() == INFLIGHT_WINDOW; },
                         std::chrono::seconds(2)));
    // Nothing more is decoded while the window is full, even though the rest of
    // the burst is already in the read buffer.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(handled.load(), INFLIGHT_WINDOW);

    FrameHeader response;
    response.type = MessageType::UNARY_RESPONSE;
    response.request_id = 1;
    const tinyrpc::Buffer empty;
    const std::uint64_t id = connection_id.load();
    reactor.post([&manager, id, response, &empty] {
        (void)manager.send_response(id, response, tinyrpc::BufferView("echo", 4),
                                    tinyrpc::BufferView("say", 3), empty.view());
    });

    EXPECT_TRUE(wait_for([&handled] { return handled.load() == INFLIGHT_WINDOW + 1; },
                         std::chrono::seconds(2)));

    reactor.stop();
    loop.join();
    manager.stop();
}

}  // namespace

// ---- scripted transport cases ----

namespace connection_scripted_test {

using tinyrpc::codec::Frame;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;
using tinyrpc::test::ScriptedTransport;

int errc(std::errc value) {
    return static_cast<int>(value);
}

// One scripted read(): `result` is what the transport returns, `error` what it
// leaves in errno and `bytes` what it stores into the destination.
struct ReadStep {
    std::ptrdiff_t result = 0;
    int error = 0;
    std::string bytes;
};

// One scripted write(): a positive result is the number of bytes put on the wire,
// 0 means the stream cannot take more right now, negative is fatal.
struct WriteStep {
    std::ptrdiff_t result = 0;
    int error = 0;
};

class NullEventHandler final : public tinyrpc::EventHandler {
public:
    bool handle_read() override { return true; }
    bool handle_write() override { return true; }
    void handle_error() override {}
    tinyrpc::NativeSocket fd() const override { return tinyrpc::INVALID_NATIVE_SOCKET; }
};

tinyrpc::Buffer encode_request(std::uint64_t request_id, std::string_view payload) {
    tinyrpc::Buffer encoded;
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    const auto result =
        tinyrpc::codec::encode_frame(header, "echo", "say", tinyrpc::BufferView(payload), encoded);
    EXPECT_TRUE(result.has_value());
    return encoded;
}

tinyrpc::Connection::FrameHandler echo_handler() {
    return [](tinyrpc::Connection& connection, const Frame& frame) {
        FrameHeader header;
        header.type = MessageType::UNARY_RESPONSE;
        header.request_id = frame.header.request_id;
        header.status = RpcStatus::OK;
        return connection.send_frame(header, frame.service_name, frame.method_name, frame.payload)
            .has_value();
    };
}

// Drives one Connection over a scripted transport. The descriptor behind the
// transport is real so the reactor can actually arm and disarm it; only the
// read and write syscalls are faked.
class ConnectionScriptedTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET,
                                        tinyrpc::INVALID_NATIVE_SOCKET};
        ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
        socket_.reset(fds[0]);
        peer_.reset(fds[1]);
        driver_ = std::make_unique<::tinyrpc::net::internal::ReactorIoDriver>(reactor_);
        ASSERT_TRUE(reactor_
                        .add(socket_.get(), &registration_,
                             tinyrpc::EventMask::READABLE | tinyrpc::EventMask::EDGE)
                        .has_value());
        arm_transport();
    }

    void TearDown() override {
        connection_.reset();
        if (socket_.valid()) {
            (void)reactor_.remove(socket_.get());
        }
    }

    void arm_transport() {
        auto transport = std::make_unique<ScriptedTransport>();
        transport_ = transport.get();
        transport_->set_fd(socket_.get());
        transport_->set_read([this](tinyrpc::MutableBufferView room) { return take_read(room); });
        transport_->set_write([this](tinyrpc::BufferView source) { return take_write(source); });
        transport_holder_ = std::move(transport);
    }

    tinyrpc::Connection& make_connection(tinyrpc::Connection::FrameHandler handler) {
        connection_ = std::make_unique<tinyrpc::Connection>(*driver_, std::move(transport_holder_),
                                                            kConnectionId, std::move(handler));
        return *connection_;
    }

    std::ptrdiff_t take_read(tinyrpc::MutableBufferView room) {
        ++read_calls_;
        if (reads_.empty()) {
            tinyrpc::test::set_socket_error(errc(std::errc::resource_unavailable_try_again));
            return -1;
        }
        const ReadStep step = std::move(reads_.front());
        reads_.pop_front();
        if (step.result > 0 && !step.bytes.empty()) {
            const std::size_t count = std::min(static_cast<std::size_t>(step.result), room.size());
            std::memcpy(room.data(), step.bytes.data(), count);
        }
        tinyrpc::test::set_socket_error(step.error);
        return step.result;
    }

    std::ptrdiff_t take_write(tinyrpc::BufferView source) {
        ++write_calls_;
        if (writes_.empty()) {
            written_.append(reinterpret_cast<const char*>(source.data()), source.size());
            return static_cast<std::ptrdiff_t>(source.size());
        }
        const WriteStep step = writes_.front();
        writes_.pop_front();
        if (step.result > 0) {
            written_.append(reinterpret_cast<const char*>(source.data()),
                            static_cast<std::size_t>(step.result));
        }
        tinyrpc::test::set_socket_error(step.error);
        return step.result;
    }

    static constexpr std::uint64_t kConnectionId = 7;

    tinyrpc::DefaultReactor reactor_;
    std::unique_ptr<::tinyrpc::net::internal::ReactorIoDriver> driver_;
    NullEventHandler registration_;
    tinyrpc::FdGuard socket_;
    tinyrpc::FdGuard peer_;
    ScriptedTransport* transport_ = nullptr;
    std::unique_ptr<tinyrpc::Transport> transport_holder_;
    std::unique_ptr<tinyrpc::Connection> connection_;
    std::deque<ReadStep> reads_;
    std::deque<WriteStep> writes_;
    std::string written_;
    int read_calls_ = 0;
    int write_calls_ = 0;
};

TEST_F(ConnectionScriptedTest, ClosesWhenThePeerGoesAway) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    reads_.push_back(ReadStep{0, 0, {}});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, ClosesOnAFatalReadError) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    reads_.push_back(ReadStep{-1, static_cast<int>(std::errc::connection_reset), {}});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, RetriesAnInterruptedRead) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    reads_.push_back(ReadStep{-1, static_cast<int>(std::errc::interrupted), {}});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_FALSE(connection.closed());
    EXPECT_GE(read_calls_, 2);
}

// A burst is decoded frame by frame and answered with a single flush: one
// send() for the whole burst, not one per response.
TEST_F(ConnectionScriptedTest, FlushesOncePerBurst) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    std::string burst = encode_request(1, "one").to_string();
    burst += encode_request(2, "two").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(burst.size()), 0, burst});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_FALSE(connection.closed());
    EXPECT_EQ(connection.frames_received(), 2U);
    EXPECT_EQ(connection.frames_sent(), 2U);
    EXPECT_EQ(write_calls_, 1);
}

TEST_F(ConnectionScriptedTest, ClosesOnAMalformedFrameHeader) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    const std::string garbage(tinyrpc::RPC_FRAME_HEADER_SIZE, '\x5a');
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(garbage.size()), 0, garbage});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
    EXPECT_EQ(connection.frames_received(), 0U);
}

TEST_F(ConnectionScriptedTest, ClosesOnAMalformedFrameBody) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    std::string frame = encode_request(3, "payload").to_string();
    // The body starts with the service name length; a prefix that promises more
    // bytes than the frame carries is the malformed shape.
    frame[tinyrpc::RPC_FRAME_HEADER_SIZE] = '\x7f';
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(frame.size()), 0, frame});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
    EXPECT_EQ(connection.frames_received(), 0U);
}

TEST_F(ConnectionScriptedTest, ClosesWhenTheFrameIsTooLargeToAnnounce) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    std::uint8_t header[tinyrpc::RPC_FRAME_HEADER_SIZE] = {};
    FrameHeader announced;
    announced.frame_size = static_cast<std::uint32_t>(tinyrpc::RPC_FRAME_MAX_TOTAL_SIZE) + 1;
    tinyrpc::codec::encode_frame_header(announced, header);
    const std::string bytes(reinterpret_cast<const char*>(header), sizeof(header));
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(bytes.size()), 0, bytes});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, WaitsForWritabilityWhenTheStreamIsFull) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    writes_.push_back(WriteStep{0, errc(std::errc::resource_unavailable_try_again)});
    std::string frame = encode_request(4, "blocked").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(frame.size()), 0, frame});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_FALSE(connection.closed());
    // Nothing left the process, so the whole frame is still queued.
    EXPECT_TRUE(written_.empty());

    EXPECT_TRUE(connection.handle_write());
    EXPECT_FALSE(connection.closed());
    EXPECT_FALSE(written_.empty());
}

TEST_F(ConnectionScriptedTest, RetriesAnInterruptedWrite) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    writes_.push_back(WriteStep{-1, errc(std::errc::interrupted)});
    std::string frame = encode_request(5, "retry").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(frame.size()), 0, frame});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_FALSE(connection.closed());
    EXPECT_EQ(connection.frames_sent(), 1U);
    EXPECT_FALSE(written_.empty());
}

TEST_F(ConnectionScriptedTest, ClosesWhenTheWriteFails) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    writes_.push_back(WriteStep{-1, errc(std::errc::bad_file_descriptor)});
    std::string frame = encode_request(6, "broken").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(frame.size()), 0, frame});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
}

// A write that fails ends the connection instead of leaving it readable: the reply is never
// going to move, and the slot the request held goes with the connection rather than staying open
// behind a write path that already broke. The failure here is found where an answer waits behind
// bytes the socket had already refused, which is the case that used to leave the peer listed.
TEST_F(ConnectionScriptedTest, ClosesAndDropsItsSlotWhenTheAnswerWriteFails) {
    std::uint64_t request_id = 0;
    tinyrpc::Connection& connection =
        make_connection([&request_id](tinyrpc::Connection&, const Frame& frame) {
            request_id = frame.header.request_id;
            return true;
        });
    std::string request = encode_request(31, "held").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(request.size()), 0, request});
    ASSERT_TRUE(connection.handle_read());
    ASSERT_EQ(request_id, 31U);
    ASSERT_FALSE(connection.closed());

    // One frame is owed when the answer arrives: the socket refused it, so the answer queues
    // behind it and the flush that follows is the one that finds the write broken.
    FrameHeader queued;
    queued.type = MessageType::UNARY_RESPONSE;
    queued.request_id = request_id;
    queued.status = RpcStatus::OK;
    writes_.push_back(WriteStep{0, errc(std::errc::resource_unavailable_try_again)});
    const tinyrpc::BufferView queued_body(std::string_view("already owed"));
    ASSERT_TRUE(connection
                    .send_frame(queued, tinyrpc::BufferView(std::string_view("echo")),
                                tinyrpc::BufferView(std::string_view("say")), queued_body)
                    .has_value());
    ASSERT_FALSE(connection.closed());

    writes_.push_back(WriteStep{-1, errc(std::errc::bad_file_descriptor)});
    FrameHeader header;
    header.type = MessageType::UNARY_RESPONSE;
    header.request_id = request_id;
    header.status = RpcStatus::OK;
    const std::string body = "a reply that never leaves";
    const auto result =
        connection.send_frame_scattered(header, "echo", "say", tinyrpc::BufferView(body));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::SOCKET_IO_ERROR);
    EXPECT_TRUE(connection.closed());
    EXPECT_FALSE(connection.finish_request(request_id))
        << "the slot went with the connection, so nothing holds the window open";
}

TEST_F(ConnectionScriptedTest, ClosesWhenTheResponseCannotBeQueued) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    transport_->set_fd(tinyrpc::INVALID_NATIVE_SOCKET);

    const tinyrpc::Buffer empty;
    const auto result = connection.send_frame(FrameHeader{}, tinyrpc::BufferView("a"),
                                              tinyrpc::BufferView("b"), empty.view());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::CONNECTION_CLOSED);
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, RejectsBytesAfterClose) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    transport_->set_fd(tinyrpc::INVALID_NATIVE_SOCKET);

    const auto result = connection.send_bytes(tinyrpc::BufferView("x"));
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::CONNECTION_CLOSED);
}

TEST_F(ConnectionScriptedTest, RejectsAServiceNameTheCodecCannotEncode) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    const std::string oversized(tinyrpc::RPC_MAX_SERVICE_NAME_LENGTH + 1, 's');
    const tinyrpc::Buffer empty;
    const auto result = connection.send_frame(FrameHeader{}, tinyrpc::BufferView(oversized),
                                              tinyrpc::BufferView("m"), empty.view());
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::LIMIT_EXCEEDED);
}

TEST_F(ConnectionScriptedTest, RejectsBytesBeyondTheWriteBacklog) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    writes_.clear();
    // A stream that never accepts anything: the backlog keeps growing until the
    // connection refuses more instead of buffering without bound.
    transport_->set_write([](tinyrpc::BufferView) { return std::ptrdiff_t{0}; });

    const std::vector<std::uint8_t> megabyte(1024U * 1024U, 0x41);
    const tinyrpc::BufferView chunk(megabyte.data(), megabyte.size());
    tinyrpc::ErrorCode last = tinyrpc::ErrorCode::OK;
    for (std::size_t i = 0; i <= tinyrpc::CONNECTION_MAX_WRITE_BACKLOG_SIZE / chunk.size(); ++i) {
        const auto queued = connection.send_bytes(chunk);
        if (!queued.has_value()) {
            last = queued.error();
            break;
        }
    }
    EXPECT_EQ(last, tinyrpc::ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_FALSE(connection.closed());

    const tinyrpc::Buffer empty;
    const auto framed = connection.send_frame(FrameHeader{}, tinyrpc::BufferView("s"),
                                              tinyrpc::BufferView("m"), empty.view());
    ASSERT_FALSE(framed.has_value());
    EXPECT_EQ(framed.error(), tinyrpc::ErrorCode::RESOURCE_EXHAUSTED);
}

TEST_F(ConnectionScriptedTest, FailsWhenTheWriteInterestCannotBeArmed) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    ASSERT_TRUE(reactor_.remove(socket_.get()).has_value());
    transport_->set_write([](tinyrpc::BufferView) { return std::ptrdiff_t{0}; });

    const tinyrpc::Buffer empty;
    const auto result = connection.send_frame(FrameHeader{}, tinyrpc::BufferView("s"),
                                              tinyrpc::BufferView("m"), empty.view());
    ASSERT_FALSE(result.has_value());
#if defined(TINYRPC_IO_IOCP)
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::NOT_FOUND);
#else
    EXPECT_EQ(result.error(), tinyrpc::ErrorCode::SOCKET_IO_ERROR);
#endif
}

TEST_F(ConnectionScriptedTest, WaitsWhenTheTransportStillOwesBytes) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    transport_->set_pending_output(12);

    const tinyrpc::Buffer empty;
    const auto result = connection.send_frame(FrameHeader{}, tinyrpc::BufferView("s"),
                                              tinyrpc::BufferView("m"), empty.view());
    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE(connection.closed());
}

TEST_F(ConnectionScriptedTest, SuspendsReadsWhenTheWindowIsFull) {
    std::size_t noted = 0;
    tinyrpc::Connection& connection =
        make_connection([&noted](tinyrpc::Connection& current, const Frame& frame) {
            current.note_request_started(frame.header.request_id, 0);
            ++noted;
            return true;
        });
    std::string burst;
    for (std::size_t i = 0; i < tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION + 4; ++i) {
        burst += encode_request(i + 1, "x").to_string();
    }
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(burst.size()), 0, burst});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_FALSE(connection.closed());
    EXPECT_EQ(noted, tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION);

    EXPECT_TRUE(connection.finish_request(1));
    EXPECT_FALSE(connection.closed());
}

TEST_F(ConnectionScriptedTest, ClosesWhenReadsCannotBeSuspended) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection& current, const Frame& frame) {
            current.note_request_started(frame.header.request_id, 0);
            return true;
        });
    ASSERT_TRUE(reactor_.remove(socket_.get()).has_value());
    std::string burst;
    for (std::size_t i = 0; i < tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION + 1; ++i) {
        burst += encode_request(i + 1, "x").to_string();
    }
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(burst.size()), 0, burst});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, SkipsReadingWhileTheWindowIsFull) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    for (std::size_t i = 0; i < tinyrpc::SERVER_MAX_INFLIGHT_PER_CONNECTION; ++i) {
        connection.note_request_started(static_cast<std::uint64_t>(i) + 1, 0);
    }
    reads_.push_back(ReadStep{0, 0, {}});

    EXPECT_TRUE(connection.handle_read());
    EXPECT_EQ(read_calls_, 0);
    EXPECT_FALSE(connection.closed());
}

TEST_F(ConnectionScriptedTest, IgnoresAnAnswerForNothingInFlight) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    EXPECT_FALSE(connection.finish_request(7));
    EXPECT_FALSE(connection.closed());
}

TEST_F(ConnectionScriptedTest, ClosesOnAnEpollError) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    connection.handle_error();
    EXPECT_TRUE(connection.closed());
    // A second report finds the descriptor already gone and still leaves the
    // connection closed rather than re-raising.
    connection.handle_error();
    EXPECT_TRUE(connection.closed());
}

TEST_F(ConnectionScriptedTest, CloseIsIdempotent) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    connection.close();
    EXPECT_TRUE(connection.closed());
    connection.close();
    EXPECT_TRUE(connection.closed());
    EXPECT_EQ(connection.frames_received(), 0U);
}

TEST_F(ConnectionScriptedTest, DropsBufferedFramesWhenTheHandlerSaysStop) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection&, const Frame&) { return false; });
    std::string frame = encode_request(9, "stop").to_string();
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(frame.size()), 0, frame});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
    EXPECT_EQ(connection.frames_received(), 1U);
}

// A reply is written from where the caller built it: the prefix the connection just
// encoded and the body it was handed leave as two buffers in one call.
TEST_F(ConnectionScriptedTest, WritesTheBodyFromTheCallersStorage) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection&, const Frame&) { return true; });
    const std::string body = "a reply body that is never copied";
    const tinyrpc::BufferView body_view(body);
    FrameHeader header;
    header.type = MessageType::UNARY_RESPONSE;
    header.request_id = 21;
    header.status = RpcStatus::OK;

    transport_->set_write_scatter([&](const tinyrpc::BufferView* parts, std::size_t count) {
        EXPECT_EQ(count, 2U);
        EXPECT_GE(parts[0].size(), tinyrpc::RPC_FRAME_HEADER_SIZE);
        EXPECT_EQ(parts[1].data(), body_view.data());
        EXPECT_EQ(parts[1].size(), body_view.size());
        std::ptrdiff_t total = 0;
        for (std::size_t index = 0; index < count; ++index) {
            total += static_cast<std::ptrdiff_t>(parts[index].size());
        }
        return total;
    });

    EXPECT_TRUE(connection.send_frame_scattered(header, "echo", "say", body_view).has_value());
    EXPECT_EQ(connection.frames_sent(), 1U);
    EXPECT_EQ(transport_->write_scatter_calls(), 1U);
    // No single buffer write ran, so the body never entered the backlog.
    EXPECT_EQ(write_calls_, 0);
}

// The first scatter write can find the socket full before taking any byte: the frame
// still queues in order and leaves whole on the next write event.
TEST_F(ConnectionScriptedTest, QueuesTheScatteredFrameWhenTheSocketWouldBlock) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection&, const Frame&) { return true; });
    const std::string body(200, 'w');
    const tinyrpc::BufferView body_view(body);
    FrameHeader header;
    header.type = MessageType::UNARY_RESPONSE;
    header.request_id = 23;
    header.status = RpcStatus::OK;

    transport_->set_write_scatter([&](const tinyrpc::BufferView*, std::size_t) -> std::ptrdiff_t {
        tinyrpc::test::set_socket_error(errc(std::errc::resource_unavailable_try_again));
        return -1;
    });

    EXPECT_TRUE(connection.send_frame_scattered(header, "echo", "say", body_view).has_value());
    EXPECT_EQ(transport_->write_scatter_calls(), 1U);
    EXPECT_EQ(written_, "");

    EXPECT_TRUE(connection.handle_write());
    tinyrpc::Buffer expected;
    EXPECT_TRUE(
        tinyrpc::codec::encode_frame(header, "echo", "say", body_view, expected).has_value());
    EXPECT_EQ(written_, expected.to_string());
}

// A socket that takes the prefix and part of the body leaves exactly that tail to be
// copied, and the frame still leaves byte for byte as one encode would have.
TEST_F(ConnectionScriptedTest, CopiesOnlyTheTailTheSocketCouldNotTake) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection&, const Frame&) { return true; });
    const std::string body(120, 'x');
    const tinyrpc::BufferView body_view(body);
    FrameHeader header;
    header.type = MessageType::UNARY_RESPONSE;
    header.request_id = 22;
    header.status = RpcStatus::OK;

    transport_->set_write_scatter([&](const tinyrpc::BufferView* parts, std::size_t count) {
        EXPECT_EQ(count, 2U);
        const std::size_t body_taken = 20;
        written_.append(reinterpret_cast<const char*>(parts[0].data()), parts[0].size());
        written_.append(reinterpret_cast<const char*>(parts[1].data()), body_taken);
        return static_cast<std::ptrdiff_t>(parts[0].size() + body_taken);
    });

    EXPECT_TRUE(connection.send_frame_scattered(header, "echo", "say", body_view).has_value());
    EXPECT_EQ(transport_->write_scatter_calls(), 1U);
    // The backlog holds the unwritten tail, and the next write event completes the frame.
    EXPECT_TRUE(connection.handle_write());

    tinyrpc::Buffer expected;
    EXPECT_TRUE(
        tinyrpc::codec::encode_frame(header, "echo", "say", body_view, expected).has_value());
    EXPECT_EQ(written_, expected.to_string());
}

// A frame that is still owed keeps its place: the next frame is copied behind it rather
// than written ahead of it.
TEST_F(ConnectionScriptedTest, KeepsTheQueueOrderWhenAnEarlierFrameIsStillOwed) {
    tinyrpc::Connection& connection =
        make_connection([](tinyrpc::Connection&, const Frame&) { return true; });
    FrameHeader first;
    first.type = MessageType::UNARY_RESPONSE;
    first.request_id = 31;
    first.status = RpcStatus::OK;
    FrameHeader second = first;
    second.request_id = 32;
    const tinyrpc::BufferView first_body("first");
    const tinyrpc::BufferView second_body("second");

    // The first frame finds a socket that cannot take anything: it stays queued whole.
    writes_.push_back(WriteStep{0, EAGAIN});
    EXPECT_TRUE(connection.send_frame(first, "echo", "say", first_body).has_value());
    EXPECT_EQ(written_, "");

    EXPECT_TRUE(connection.send_frame_scattered(second, "echo", "say", second_body).has_value());
    EXPECT_EQ(transport_->write_scatter_calls(), 0U);
    EXPECT_TRUE(connection.handle_write());

    tinyrpc::Buffer expected;
    EXPECT_TRUE(
        tinyrpc::codec::encode_frame(first, "echo", "say", first_body, expected).has_value());
    tinyrpc::Buffer second_encoded;
    EXPECT_TRUE(tinyrpc::codec::encode_frame(second, "echo", "say", second_body, second_encoded)
                    .has_value());
    expected.append(second_encoded.view());
    EXPECT_EQ(written_, expected.to_string());
}

// Every frame carries its checksum, whatever the peer advertised: the field is part of the
// header, not an option a negotiation can switch on.
TEST_F(ConnectionScriptedTest, WritesTheChecksumOnEveryFrame) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    FrameHeader header;
    header.type = MessageType::UNARY_RESPONSE;
    header.request_id = 51;
    const tinyrpc::BufferView body("checksum body");
    ASSERT_TRUE(connection.send_frame(header, "echo", "say", body).has_value());
    ASSERT_FALSE(written_.empty());
    const std::string wire = written_;
    EXPECT_EQ(wire.size(), tinyrpc::codec::frame_total_size(4, 3, body.size()));
    const auto parsed =
        tinyrpc::codec::decode_frame_header(tinyrpc::BufferView(wire.data(), wire.size()));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_NE(parsed->checksum, 0U);
    // The receiver reads it back out of the bytes that were written, body included.
    const auto frame =
        tinyrpc::codec::decode_frame(parsed.value(), tinyrpc::BufferView(wire.data(), wire.size()));
    ASSERT_TRUE(frame.has_value()) << tinyrpc::to_string(frame.error());
    EXPECT_EQ(
        std::string(reinterpret_cast<const char*>(frame->payload.data()), frame->payload.size()),
        "checksum body");
}

// A corrupted frame closes the connection and is counted: the bytes arrived wrong, which is a
// different thing from a peer that broke the protocol, and the counter is what makes the
// difference visible after the connection is gone.
TEST_F(ConnectionScriptedTest, ClosesOnAFrameWhoseChecksumDoesNotMatch) {
    tinyrpc::Connection& connection = make_connection(echo_handler());
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = 71;
    tinyrpc::Buffer encoded;
    ASSERT_TRUE(
        tinyrpc::codec::encode_frame(header, "echo", "say", tinyrpc::BufferView("body"), encoded)
            .has_value());
    std::string wire = encoded.to_string();
    wire.back() = static_cast<char>(wire.back() ^ 0x20);
    const std::uint64_t before = tinyrpc::frame_checksum_mismatches().load();

    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(wire.size()), 0, wire});
    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
    EXPECT_EQ(tinyrpc::frame_checksum_mismatches().load(), before + 1U);
}

}  // namespace connection_scripted_test
