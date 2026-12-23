
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/acceptor.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/periodic_timer.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::codec::Frame;
using tinyrpc::codec::FrameHeader;

tinyrpc::Connection::FrameHandler ignore_frames() {
    return [](tinyrpc::Connection&, const Frame&) { return true; };
}

// One end of a connected socket pair; the other end is closed, so the socket is
// a real, registerable descriptor that never delivers anything.
tinyrpc::FdGuard make_peer() {
    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    EXPECT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    tinyrpc::test::close_socket(fds[1]);
    return tinyrpc::FdGuard(fds[0]);
}

TEST(ConnectionManagerTest, RefusesAPeerBeforeTheClockRuns) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());

    const auto adopted = manager.adopt(make_peer());
    ASSERT_FALSE(adopted.has_value());
    EXPECT_EQ(adopted.error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(manager.accepted_count(), 0U);
}

TEST(ConnectionManagerTest, RefusesAnEmptyDescriptorOnceStarted) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());
    ASSERT_TRUE(manager.start_shared(0).has_value());

    const auto adopted = manager.adopt(tinyrpc::FdGuard());
    ASSERT_FALSE(adopted.has_value());
    EXPECT_EQ(adopted.error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(ConnectionManagerTest, StartsTheClockWithoutAListener) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());

    // No clock yet: a timer armed here would never fire, so the manager says so
    // instead of handing out an id nobody can cancel.
    EXPECT_EQ(manager.schedule_timer(10, [] {}), 0U);

    ASSERT_TRUE(manager.start_shared(0).has_value());
    ASSERT_TRUE(manager.start_shared(0).has_value());
    const std::uint64_t id = manager.schedule_timer(10, [] {});
    EXPECT_NE(id, 0U);
    EXPECT_TRUE(manager.cancel_timer(id));
    EXPECT_FALSE(manager.cancel_timer(id));
    EXPECT_FALSE(manager.cancel_timer(0));
}

TEST(ConnectionManagerTest, AdoptsPeersOnceStarted) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());
    ASSERT_TRUE(manager.start_shared(0).has_value());

    ASSERT_TRUE(manager.adopt(make_peer()).has_value());
    ASSERT_TRUE(manager.adopt(make_peer()).has_value());
    EXPECT_EQ(manager.connection_count(), 2U);
    EXPECT_EQ(manager.accepted_count(), 2U);

    manager.stop();
    EXPECT_EQ(manager.connection_count(), 0U);
}

TEST(ConnectionManagerTest, ReportsAnAnswerForAnUnknownPeer) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());
    ASSERT_TRUE(manager.start_shared(0).has_value());

    const tinyrpc::Buffer empty;
    const auto answered = manager.send_response(4242, FrameHeader{}, tinyrpc::BufferView("s"),
                                                tinyrpc::BufferView("m"), empty.view());
    ASSERT_FALSE(answered.has_value());
    EXPECT_EQ(answered.error(), ErrorCode::NOT_FOUND);
}

TEST(ConnectionManagerTest, NormalisesTheOptionsThatCannotBeZero) {
    tinyrpc::DefaultReactor reactor;
    tinyrpc::ConnectionManager::Options options;
    options.max_connections = 0;
    options.idle_sweep_interval_ms = 0;
    options.tick_ms = 0;
    tinyrpc::ConnectionManager manager(reactor, ignore_frames(), options);

    EXPECT_EQ(manager.options().max_connections, 1U);
    EXPECT_EQ(manager.options().idle_sweep_interval_ms, tinyrpc::CONNECTION_IDLE_SWEEP_INTERVAL_MS);
    EXPECT_EQ(manager.options().tick_ms, tinyrpc::TIMER_WHEEL_TICK_MS);
}

TEST(ConnectionManagerTest, ReportsAnAddressItCannotBind) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());

    const auto started = manager.start("999.999.999.999", 0);
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(manager.port(), 0);
    EXPECT_EQ(manager.connection_count(), 0U);
}

TEST(ConnectionManagerTest, StartsTwiceWithoutRebinding) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager manager(reactor, ignore_frames());
    ASSERT_TRUE(manager.start("127.0.0.1", 0).has_value());
    const std::uint16_t port = manager.port();
    ASSERT_NE(port, 0);

    ASSERT_TRUE(manager.start("127.0.0.1", 0).has_value());
    EXPECT_EQ(manager.port(), port);
}

// The acceptor is a plain event handler: it answers with whatever its callback decides, and
// an error report unregisters the listener instead of leaving a broken descriptor in the set.
TEST(AcceptorTest, ReportsThroughItsOwner) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto listener = tinyrpc::listen_tcp("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const tinyrpc::NativeSocket fd = listener->fd();
    const std::uint16_t port = listener->port();

    int calls = 0;
    tinyrpc::Acceptor acceptor(reactor, std::move(*listener), [&calls] {
        ++calls;
        return true;
    });
    ASSERT_TRUE(acceptor.start().has_value());

    EXPECT_TRUE(acceptor.handle_read());
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(acceptor.handle_write());
    EXPECT_EQ(acceptor.fd(), fd);
    EXPECT_EQ(acceptor.port(), port);
    EXPECT_EQ(acceptor.family(), AF_INET);

    acceptor.handle_error();
    // The listener is already unregistered, so a second report finds nothing to remove and
    // still leaves the handler's descriptor unchanged.
    acceptor.handle_error();
    EXPECT_EQ(acceptor.fd(), fd);
}

TEST(AcceptorTest, StopsListeningWithoutACallback) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto listener = tinyrpc::listen_tcp("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    tinyrpc::Acceptor acceptor(reactor, std::move(*listener), nullptr);

    EXPECT_FALSE(acceptor.handle_read());
}

TEST(PeriodicTimerTest, TicksOnEveryRead) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());

    int ticks = 0;
    ::tinyrpc::net::internal::PeriodicTimer timer(reactor, 50, [&ticks] { ++ticks; });
    ASSERT_TRUE(timer.valid());

    EXPECT_TRUE(timer.handle_read());
    EXPECT_EQ(ticks, 1);
    EXPECT_TRUE(timer.handle_read());
    EXPECT_EQ(ticks, 2);
    EXPECT_TRUE(timer.handle_write());

    timer.handle_error();
    timer.handle_error();
}

}  // namespace
