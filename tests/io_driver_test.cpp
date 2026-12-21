#include "tinyrpc/net/io_driver.hpp"
#include "test_socket_compat.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

#include "gtest/gtest.h"
#include "scripted_transport.hpp"

namespace {

using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::codec::RpcStatus;

int errc(std::errc value) {
    return static_cast<int>(std::make_error_code(value).value());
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

// A transport whose writes accept everything, used by the scripted driver tests.
class StubTransport final : public tinyrpc::Transport {
public:
    tinyrpc::NativeSocket fd() const noexcept override {
        return static_cast<tinyrpc::NativeSocket>(11);
    }
    std::ptrdiff_t read(tinyrpc::MutableBufferView) override { return -1; }
    std::ptrdiff_t write(tinyrpc::BufferView source) override {
        written.append(reinterpret_cast<const char*>(source.data()), source.size());
        return static_cast<std::ptrdiff_t>(source.size());
    }

    std::string written;
};

// A driver with scripted completions, used to prove Connection talks only to the
// seam and never reads errno or a concrete reactor.
class ScriptedIoDriver final : public tinyrpc::IoDriver {
public:
    struct ReadReply {
        tinyrpc::IoResult result;
        std::string bytes;
    };

    tinyrpc::IoResult read(tinyrpc::Transport&, tinyrpc::MutableBufferView destination) override {
        ++read_calls;
        if (reads.empty()) {
            return tinyrpc::IoResult::status_only(tinyrpc::IoStatus::WOULD_BLOCK);
        }
        ReadReply reply = std::move(reads.front());
        reads.pop_front();
        if (reply.result.ok() && reply.result.bytes > 0) {
            const std::size_t count =
                std::min(static_cast<std::size_t>(reply.result.bytes), destination.size());
            std::memcpy(destination.data(), reply.bytes.data(), count);
            reply.result.bytes = static_cast<std::ptrdiff_t>(count);
        }
        return reply.result;
    }

    tinyrpc::IoResult write(tinyrpc::Transport& transport, tinyrpc::BufferView source) override {
        ++write_calls;
        if (write_would_block) {
            return tinyrpc::IoResult::status_only(tinyrpc::IoStatus::WOULD_BLOCK);
        }
        const std::ptrdiff_t moved = transport.write(source);
        if (moved >= 0) {
            return tinyrpc::IoResult::success(moved);
        }
        return tinyrpc::IoResult::status_only(tinyrpc::IoStatus::FAILED);
    }

    tinyrpc::IoResult write_scatter(tinyrpc::Transport& transport, const tinyrpc::BufferView* parts,
                                    std::size_t count) override {
        ++scatter_calls;
        const std::ptrdiff_t moved = transport.write_scatter(parts, count);
        if (moved >= 0) {
            return tinyrpc::IoResult::success(moved);
        }
        return tinyrpc::IoResult::status_only(tinyrpc::IoStatus::FAILED);
    }

    tinyrpc::Expected<void> add(tinyrpc::NativeSocket, tinyrpc::EventHandler*,
                                tinyrpc::EventMask) override {
        return tinyrpc::make_ok();
    }
    tinyrpc::Expected<void> modify(tinyrpc::NativeSocket fd, tinyrpc::EventMask events) override {
        modified.emplace_back(fd, events);
        return tinyrpc::make_ok();
    }
    tinyrpc::Expected<void> remove(tinyrpc::NativeSocket fd) override {
        removed.push_back(fd);
        return tinyrpc::make_ok();
    }
    tinyrpc::Expected<void> add_timer(tinyrpc::EventHandler*, std::uint32_t) override {
        ++timers_added;
        return tinyrpc::make_ok();
    }
    void remove_timer(tinyrpc::EventHandler*) override { ++timers_removed; }
    void post(std::function<void()> task) override {
        if (task) {
            task();
        }
    }

    std::deque<ReadReply> reads;
    bool write_would_block = false;
    std::vector<std::pair<tinyrpc::NativeSocket, tinyrpc::EventMask>> modified;
    std::vector<tinyrpc::NativeSocket> removed;
    int read_calls = 0;
    int write_calls = 0;
    int scatter_calls = 0;
    int timers_added = 0;
    int timers_removed = 0;
};

class NullEventHandler final : public tinyrpc::EventHandler {
public:
    explicit NullEventHandler(tinyrpc::NativeSocket fd) noexcept : fd_(fd) {}

    bool handle_read() override { return true; }
    bool handle_write() override { return true; }
    void handle_error() override {}
    tinyrpc::NativeSocket fd() const override { return fd_; }

private:
    tinyrpc::NativeSocket fd_;
};

TEST(IoResultTest, ExposesEveryOutcome) {
    EXPECT_TRUE(tinyrpc::IoResult::success(4).ok());
    EXPECT_EQ(tinyrpc::IoResult::success(4).bytes, 4);
    EXPECT_TRUE(tinyrpc::IoResult::status_only(tinyrpc::IoStatus::WOULD_BLOCK).would_block());
    EXPECT_TRUE(tinyrpc::IoResult::status_only(tinyrpc::IoStatus::INTERRUPTED).interrupted());
    EXPECT_TRUE(tinyrpc::IoResult::status_only(tinyrpc::IoStatus::PEER_CLOSED).peer_closed());
    EXPECT_TRUE(tinyrpc::IoResult::status_only(tinyrpc::IoStatus::FAILED).failed());
    EXPECT_FALSE(tinyrpc::IoResult::status_only(tinyrpc::IoStatus::FAILED).ok());
}

TEST(ReactorIoDriverTest, TranslatesReadOutcomes) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    ::tinyrpc::net::internal::ReactorIoDriver driver(reactor);
    tinyrpc::test::ScriptedTransport transport;
    std::uint8_t buffer[8] = {};
    const tinyrpc::MutableBufferView destination(buffer, sizeof(buffer));

    transport.set_read([&transport](tinyrpc::MutableBufferView room) {
        transport.set_errno(0);
        std::memcpy(room.data(), "abc", 3);
        return std::ptrdiff_t{3};
    });
    tinyrpc::IoResult result = driver.read(transport, destination);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.bytes, 3);

    transport.set_read([&transport](tinyrpc::MutableBufferView) {
        transport.set_errno(0);
        return std::ptrdiff_t{0};
    });
    result = driver.read(transport, destination);
    EXPECT_TRUE(result.peer_closed());

    transport.set_read([&transport](tinyrpc::MutableBufferView) {
        transport.set_errno(errc(std::errc::interrupted));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.read(transport, destination).interrupted());

    transport.set_read([&transport](tinyrpc::MutableBufferView) {
        transport.set_errno(errc(std::errc::resource_unavailable_try_again));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.read(transport, destination).would_block());

    transport.set_read([&transport](tinyrpc::MutableBufferView) {
        transport.set_errno(errc(std::errc::bad_file_descriptor));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.read(transport, destination).failed());
}

TEST(ReactorIoDriverTest, TranslatesWriteAndScatterOutcomes) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    ::tinyrpc::net::internal::ReactorIoDriver driver(reactor);
    tinyrpc::test::ScriptedTransport transport;
    const tinyrpc::BufferView source("hello");

    transport.set_write([](tinyrpc::BufferView) { return std::ptrdiff_t{5}; });
    tinyrpc::IoResult result = driver.write(transport, source);
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.bytes, 5);

    transport.set_write([&transport](tinyrpc::BufferView) {
        transport.set_errno(errc(std::errc::resource_unavailable_try_again));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.write(transport, source).would_block());

    transport.set_write([&transport](tinyrpc::BufferView) {
        transport.set_errno(errc(std::errc::interrupted));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.write(transport, source).interrupted());

    transport.set_write_scatter([&transport](const tinyrpc::BufferView*, std::size_t) {
        transport.set_errno(errc(std::errc::bad_file_descriptor));
        return std::ptrdiff_t{-1};
    });
    EXPECT_TRUE(driver.write_scatter(transport, &source, 1).failed());
}

TEST(ReactorIoDriverTest, PrefersTheVerdictTheTransportOwns) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    ::tinyrpc::net::internal::ReactorIoDriver driver(reactor);
    tinyrpc::test::ScriptedTransport transport;
    std::uint8_t buffer[4] = {};
    const tinyrpc::MutableBufferView destination(buffer, sizeof(buffer));
    const tinyrpc::BufferView source("hi");

    // A record layer says "try later" while the platform error says the descriptor is broken:
    // the transport is the one that knows, because the call never reached the socket.
    transport.set_read([&transport](tinyrpc::MutableBufferView) {
        transport.set_errno(errc(std::errc::bad_file_descriptor));
        return std::ptrdiff_t{-1};
    });
    transport.set_write([&transport](tinyrpc::BufferView) {
        transport.set_errno(errc(std::errc::bad_file_descriptor));
        return std::ptrdiff_t{-1};
    });
    transport.set_write_scatter([&transport](const tinyrpc::BufferView*, std::size_t) {
        transport.set_errno(errc(std::errc::bad_file_descriptor));
        return std::ptrdiff_t{-1};
    });
    transport.set_last_status(tinyrpc::IoStatus::WOULD_BLOCK);
    EXPECT_TRUE(driver.read(transport, destination).would_block());
    EXPECT_TRUE(driver.write(transport, source).would_block());
    EXPECT_TRUE(driver.write_scatter(transport, &source, 1).would_block());

    // Without a verdict of its own the transport leaves the platform error in charge.
    transport.set_last_status(std::nullopt);
    EXPECT_TRUE(driver.read(transport, destination).failed());
}

TEST(ReactorIoDriverTest, ForwardsInterestTimerAndPostCalls) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    ::tinyrpc::net::internal::ReactorIoDriver driver(reactor);

    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    tinyrpc::FdGuard first(fds[0]);
    tinyrpc::FdGuard second(fds[1]);
    NullEventHandler handler(first.get());

    ASSERT_TRUE(
        driver.add(first.get(), &handler, tinyrpc::EventMask::READABLE | tinyrpc::EventMask::EDGE)
            .has_value());
    EXPECT_TRUE(driver.modify(first.get(), tinyrpc::EventMask::WRITABLE).has_value());
    EXPECT_TRUE(driver.remove(first.get()).has_value());
    EXPECT_TRUE(driver.add_timer(&handler, 1000).has_value());
    driver.remove_timer(&handler);

    driver.post([] {});
    EXPECT_TRUE(driver.is_open());
    EXPECT_TRUE(driver.running());
    driver.stop();
    EXPECT_FALSE(driver.running());
}

TEST(ConnectionDriverTest, RoutesReadsWritesAndInterestThroughDriver) {
    tinyrpc::Buffer request = encode_request(1, "payload");
    ScriptedIoDriver driver;
    ScriptedIoDriver::ReadReply reply;
    reply.result = tinyrpc::IoResult::success(static_cast<std::ptrdiff_t>(request.size()));
    reply.bytes.assign(reinterpret_cast<const char*>(request.data()), request.size());
    driver.reads.push_back(std::move(reply));
    driver.write_would_block = true;

    tinyrpc::Connection connection(
        driver, std::make_unique<StubTransport>(), 3,
        [](tinyrpc::Connection& current, const tinyrpc::codec::Frame& frame) {
            FrameHeader header;
            header.type = MessageType::UNARY_RESPONSE;
            header.request_id = frame.header.request_id;
            header.status = RpcStatus::OK;
            return current.send_frame(header, frame.service_name, frame.method_name, frame.payload)
                .has_value();
        });
    EXPECT_EQ(&connection.io_driver(), &driver);

    // The first driver read supplies the whole request; the second returns would-block.
    // The echo response is written through the driver, which reports a full socket and
    // therefore makes Connection arm writability through the seam.
    EXPECT_TRUE(connection.handle_read());
    EXPECT_EQ(driver.read_calls, 2);
    EXPECT_EQ(driver.write_calls, 1);
    ASSERT_FALSE(driver.modified.empty());
    EXPECT_EQ(driver.modified.back().second, tinyrpc::EventMask::EDGE |
                                                 tinyrpc::EventMask::READABLE |
                                                 tinyrpc::EventMask::WRITABLE);
    EXPECT_FALSE(connection.closed());

    driver.write_would_block = false;
    EXPECT_TRUE(connection.handle_write());
    EXPECT_EQ(connection.frames_received(), 1U);
    EXPECT_EQ(connection.frames_sent(), 1U);
    connection.handle_error();
    EXPECT_TRUE(connection.closed());
    ASSERT_FALSE(driver.removed.empty());
    EXPECT_EQ(driver.removed.back(), 11);
}

TEST(ConnectionManagerDriverTest, AcceptsInjectedDriverForTimers) {
    ScriptedIoDriver driver;
    tinyrpc::ConnectionManager manager(
        driver, [](tinyrpc::Connection&, const tinyrpc::codec::Frame&) { return true; });
    ASSERT_TRUE(manager.start_shared(12345).has_value());
    EXPECT_EQ(driver.timers_added, 1);
    manager.stop();
    EXPECT_EQ(driver.timers_removed, 1);
}

}  // namespace
