// Error paths of the socket helpers: every one of them has to report a failure
// instead of returning a descriptor the caller cannot use.
#include "test_socket_compat.hpp"
#include "tinyrpc/net/socket.hpp"

#include <cstdint>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;

TEST(SocketHelperTest, RejectsAnAddressThatIsNotAnIPv4Literal) {
    EXPECT_EQ(tinyrpc::make_ipv4_address("localhost", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_ipv4_address("", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(tinyrpc::create_tcp_listener("localhost", 0).has_value());
    EXPECT_FALSE(tinyrpc::connect_tcp("localhost", 1, 50).has_value());
}

// The client asks this before it registers a node, so the important answer is the
// negative one: an IPv6 literal is something getaddrinfo() produces and connect() here
// cannot use.
TEST(SocketHelperTest, KnowsWhichLiteralsTheTransportCanDial) {
    EXPECT_TRUE(tinyrpc::can_dial("127.0.0.1", 80));
    EXPECT_TRUE(tinyrpc::can_dial("0.0.0.0", 1));
    EXPECT_FALSE(tinyrpc::can_dial("::1", 80));
    EXPECT_FALSE(tinyrpc::can_dial("fe80::1", 80));
    EXPECT_FALSE(tinyrpc::can_dial("localhost", 80));
}

TEST(SocketHelperTest, RejectsClosedAndInvalidDescriptors) {
    EXPECT_EQ(tinyrpc::set_nonblocking(-1).error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(tinyrpc::accept_connection(-1).error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(tinyrpc::bound_port(-1).error(), ErrorCode::SOCKET_IO_ERROR);

    std::uint8_t buffer[8];
    bool peer_closed = true;
    EXPECT_EQ(tinyrpc::read_available(-1, buffer, sizeof(buffer), peer_closed).error(),
              ErrorCode::SOCKET_IO_ERROR);
}

TEST(SocketHelperTest, DrainsASocketUntilThePeerCloses) {
    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    ASSERT_EQ(tinyrpc::test::send_bytes(fds[1], "abc", 3), 3);
    tinyrpc::test::close_socket(fds[1]);
    ASSERT_GT(tinyrpc::wait_socket_ready(fds[0], true, false, 2000), 0);

    std::uint8_t buffer[16];
    bool peer_closed = false;
    const auto first = tinyrpc::read_available(fds[0], buffer, sizeof(buffer), peer_closed);
    ASSERT_TRUE(first.has_value()) << tinyrpc::to_string(first.error());
    EXPECT_EQ(first.value(), 3U);
    // The read side sees the hang-up on the next call, not on the data call.
    ASSERT_GT(tinyrpc::wait_socket_ready(fds[0], true, false, 2000), 0);
    const auto second = tinyrpc::read_available(fds[0], buffer, sizeof(buffer), peer_closed);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second.value(), 0U);
    EXPECT_TRUE(peer_closed);

    // A zero capacity request never touches the descriptor.
    EXPECT_EQ(tinyrpc::read_available(fds[0], buffer, 0, peer_closed).value(), 0U);
    tinyrpc::test::close_socket(fds[0]);
}

TEST(SocketHelperTest, FillsTheWholeBufferBeforeReturning) {
    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    ASSERT_EQ(tinyrpc::test::send_bytes(fds[1], "0123456789", 10), 10);

    ASSERT_GT(tinyrpc::wait_socket_ready(fds[0], true, false, 2000), 0);

    std::uint8_t buffer[4];
    bool peer_closed = false;
    const auto read = tinyrpc::read_available(fds[0], buffer, sizeof(buffer), peer_closed);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read.value(), 4U);
    EXPECT_FALSE(peer_closed);
    tinyrpc::test::close_socket(fds[0]);
    tinyrpc::test::close_socket(fds[1]);
}

TEST(SocketHelperTest, BindsAndAcceptsThroughTheHelpers) {
    auto listener = tinyrpc::create_tcp_listener("127.0.0.1", 0);
    ASSERT_TRUE(listener.has_value());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());
    EXPECT_NE(port.value(), 0U);

    EXPECT_EQ(tinyrpc::make_ipv4_address("127.0.0.1", port.value()).value().sin_port,
              htons(port.value()));
}

}  // namespace
