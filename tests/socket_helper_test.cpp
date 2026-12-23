// Error paths of the socket helpers: every one of them has to report a failure
// instead of returning a descriptor the caller cannot use.
#include "test_socket_compat.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/socket.hpp"

#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;

TEST(SocketHelperTest, ParsesLiteralsOfBothFamiliesIntoOneAddress) {
    const auto ipv4 = tinyrpc::make_socket_address("127.0.0.1", 8080);
    ASSERT_TRUE(ipv4.has_value()) << tinyrpc::to_string(ipv4.error());
    EXPECT_EQ(ipv4->family(), AF_INET);
    EXPECT_EQ(ipv4->length, static_cast<tinyrpc::SocketLength>(sizeof(sockaddr_in)));

    const auto bracketed = tinyrpc::make_socket_address("[::1]", 8080);
    ASSERT_TRUE(bracketed.has_value()) << tinyrpc::to_string(bracketed.error());
    EXPECT_EQ(bracketed->family(), AF_INET6);
    EXPECT_EQ(bracketed->length, static_cast<tinyrpc::SocketLength>(sizeof(sockaddr_in6)));

    // A bare literal is the same address as the bracketed one: the brackets are syntax for
    // a host that carries a port, not part of the address.
    const auto bare = tinyrpc::make_socket_address("::1", 8080);
    ASSERT_TRUE(bare.has_value()) << tinyrpc::to_string(bare.error());
    EXPECT_EQ(std::memcmp(&bare->storage, &bracketed->storage, sizeof(bracketed->storage)), 0);

    // The same literal on another port is another address, so the port really travelled.
    const auto other_port = tinyrpc::make_socket_address("[::1]", 8081);
    ASSERT_TRUE(other_port.has_value());
    EXPECT_NE(std::memcmp(&other_port->storage, &bracketed->storage, sizeof(bracketed->storage)),
              0);

    const auto any = tinyrpc::make_socket_address("[::]", 0);
    ASSERT_TRUE(any.has_value()) << tinyrpc::to_string(any.error());
    EXPECT_EQ(any->family(), AF_INET6);
}

TEST(SocketHelperTest, RefusesTheAddressFormsThisTransportDoesNotCarry) {
    // A zone id is link scoped: accepting the text without applying a scope id would dial
    // the wrong interface, so the whole form stays refused.
    EXPECT_EQ(tinyrpc::make_socket_address("fe80::1%eth0", 80).error(),
              ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_socket_address("[fe80::1%eth0]", 80).error(),
              ErrorCode::INVALID_ARGUMENT);
    // A half bracketed or empty form is a typo, not a host.
    EXPECT_EQ(tinyrpc::make_socket_address("[::1", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_socket_address("::1]", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_socket_address("[]", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_socket_address("", 80).error(), ErrorCode::INVALID_ARGUMENT);
    // The v4-only helper still refuses a v6 literal, so its callers see no new success.
    EXPECT_EQ(tinyrpc::make_ipv4_address("::1", 80).error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(SocketHelperTest, RejectsAnAddressThatIsNotAnIPv4Literal) {
    EXPECT_EQ(tinyrpc::make_ipv4_address("localhost", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::make_ipv4_address("", 80).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_FALSE(tinyrpc::create_tcp_listener("localhost", 0).has_value());
    EXPECT_FALSE(tinyrpc::connect_tcp("localhost", 1, 50).has_value());
    // A name is refused by the parser before any socket call, and a v6 literal no longer is: the
    // failure below is a dial nobody answered instead of one that was never attempted.
    EXPECT_EQ(tinyrpc::connect_tcp("::1", 1, 50).error(), ErrorCode::SOCKET_IO_ERROR);
}

// The client asks this before it registers a node, so the negative answer is the one that
// matters: a name is something getaddrinfo() produces and this layer cannot use, while a literal
// of either family is something its dial can reach.
TEST(SocketHelperTest, KnowsWhichLiteralsTheTransportCanDial) {
    EXPECT_TRUE(tinyrpc::can_dial("127.0.0.1", 80));
    EXPECT_TRUE(tinyrpc::can_dial("0.0.0.0", 1));
    EXPECT_TRUE(tinyrpc::can_dial("::1", 80));
    EXPECT_TRUE(tinyrpc::can_dial("fe80::1", 80));
    EXPECT_FALSE(tinyrpc::can_dial("localhost", 80));
}

// A host goes into a request header bracketed only when it is a v6 literal, and the bracket the
// writer adds is the one the parser strips: the two have to agree or a dial reaches a host whose
// own name it cannot state.
TEST(SocketHelperTest, BracketsAHostOnlyWhenItNeedsIt) {
    EXPECT_EQ(tinyrpc::bracketed_host("::1"), "[::1]");
    EXPECT_EQ(tinyrpc::bracketed_host("[::1]"), "[::1]");
    EXPECT_EQ(tinyrpc::bracketed_host("127.0.0.1"), "127.0.0.1");
    EXPECT_EQ(tinyrpc::bracketed_host("example.com"), "example.com");
    EXPECT_EQ(*tinyrpc::unbracket_host(tinyrpc::bracketed_host("fe80::1")), "fe80::1");
}

TEST(SocketHelperTest, RejectsClosedAndInvalidDescriptors) {
    EXPECT_EQ(tinyrpc::set_nonblocking(-1).error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(tinyrpc::accept_connection(-1).error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(tinyrpc::bound_port(-1).error(), ErrorCode::SOCKET_IO_ERROR);
    EXPECT_EQ(tinyrpc::socket_family(-1).error(), ErrorCode::SOCKET_IO_ERROR);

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

// A socket is created for the family the caller asked for, and the family it ended up
// with is read back from the kernel instead of remembered: the backend that has to
// pre-create its accept socket learns the listener's family that way. The read-back needs
// a bound socket -- Winsock answers getsockname() on an unbound socket with WSAEINVAL, so
// probing before bind would report a failure that says nothing about the family.
TEST(SocketHelperTest, ReportsTheFamilyASocketWasCreatedWith) {
    const auto ipv4 = tinyrpc::create_tcp_socket(AF_INET);
    ASSERT_TRUE(ipv4.has_value()) << tinyrpc::to_string(ipv4.error());
    const auto address = tinyrpc::make_socket_address("127.0.0.1", 0);
    ASSERT_TRUE(address.has_value());
    const auto bound = tinyrpc::bind_socket(ipv4->get(), address.value());
    ASSERT_TRUE(bound.has_value()) << tinyrpc::to_string(bound.error());
    const auto family = tinyrpc::socket_family(ipv4->get());
    ASSERT_TRUE(family.has_value());
    EXPECT_EQ(family.value(), AF_INET);
}

TEST(SocketHelperTest, CreatesAnIPv6SocketWhereTheHostCarriesOne) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "this host cannot bind the IPv6 loopback";
    }
    const auto ipv6 = tinyrpc::create_tcp_socket(AF_INET6);
    ASSERT_TRUE(ipv6.has_value()) << tinyrpc::to_string(ipv6.error());
    const auto address = tinyrpc::make_socket_address("::1", 0);
    ASSERT_TRUE(address.has_value());
    const auto bound = tinyrpc::bind_socket(ipv6->get(), address.value());
    ASSERT_TRUE(bound.has_value()) << tinyrpc::to_string(bound.error());
    const auto family = tinyrpc::socket_family(ipv6->get());
    ASSERT_TRUE(family.has_value());
    EXPECT_EQ(family.value(), AF_INET6);
}

// A family this transport does not carry is a caller bug, not a socket failure.
TEST(SocketHelperTest, RefusesASocketFamilyThisTransportDoesNotCarry) {
    EXPECT_EQ(tinyrpc::create_tcp_socket(AF_UNSPEC).error(), ErrorCode::INVALID_ARGUMENT);
}

// The listener and the dialer are now compositions over these four, so they are exercised
// on their own: one binds, one listens, one connects, one accepts.
TEST(SocketHelperTest, BindsListensConnectsAndAcceptsThroughThePrimitives) {
    const auto listen_address = tinyrpc::make_socket_address("127.0.0.1", 0);
    ASSERT_TRUE(listen_address.has_value());
    auto listener = tinyrpc::create_tcp_socket(listen_address->family());
    ASSERT_TRUE(listener.has_value());
    const auto bound = tinyrpc::bind_socket(listener->get(), listen_address.value());
    ASSERT_TRUE(bound.has_value()) << tinyrpc::to_string(bound.error());
    const auto listening = tinyrpc::listen_socket(listener->get(), 8);
    ASSERT_TRUE(listening.has_value()) << tinyrpc::to_string(listening.error());
    const auto port = tinyrpc::bound_port(listener->get());
    ASSERT_TRUE(port.has_value());

    auto client = tinyrpc::create_tcp_socket(AF_INET);
    ASSERT_TRUE(client.has_value());
    const auto dial_address = tinyrpc::make_socket_address("127.0.0.1", port.value());
    ASSERT_TRUE(dial_address.has_value());
    const auto connected = tinyrpc::connect_socket(client->get(), dial_address.value(), 2000);
    ASSERT_TRUE(connected.has_value()) << tinyrpc::to_string(connected.error());
    ASSERT_GT(tinyrpc::wait_socket_ready(listener->get(), true, false, 2000), 0);
    auto accepted = tinyrpc::accept_socket(listener->get());
    ASSERT_TRUE(accepted.has_value()) << tinyrpc::to_string(accepted.error());
}

// An address with no length is one a caller can build but no syscall can use.
TEST(SocketHelperTest, RefusesAnAddressThatCarriesNoLength) {
    auto socket = tinyrpc::create_tcp_socket(AF_INET);
    ASSERT_TRUE(socket.has_value());
    const tinyrpc::SocketAddress empty{};
    EXPECT_EQ(tinyrpc::bind_socket(socket->get(), empty).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(tinyrpc::connect_socket(socket->get(), empty, 100).error(),
              ErrorCode::INVALID_ARGUMENT);
}

// The listener is the pair a server used to hold by hand: the descriptor and the port it
// hoped for. Reading the port back once, inside, is what lets port 0 be a real answer.
TEST(SocketHelperTest, AListenerReportsThePortTheKernelChose) {
    auto listener = tinyrpc::listen_tcp("127.0.0.1", 0, 4);
    ASSERT_TRUE(listener.has_value()) << tinyrpc::to_string(listener.error());
    EXPECT_NE(listener->port(), 0U);
    EXPECT_EQ(listener->family(), AF_INET);
    EXPECT_EQ(listener->address().family(), AF_INET);
    EXPECT_EQ(listener->address().port(), listener->port());

    // Handing the descriptor to an accept loop does not lose the address: the server that
    // just gave the socket away can still report where it is listening.
    const tinyrpc::FdGuard fd = std::move(*listener).release();
    EXPECT_TRUE(fd.valid());
    EXPECT_NE(listener->port(), 0U);
}

// The first thing in this transport that serves the other family, and the policy is stated
// rather than inherited: a v6 listener is v6-only, so a v4 dial to the same port is refused
// instead of arriving as a mapped peer.
TEST(SocketHelperTest, ServesAV6ListenerWithOneFamilyOnly) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "this host cannot serve on the IPv6 loopback";
    }
    auto listener = tinyrpc::listen_tcp("::1", 0, 4);
    ASSERT_TRUE(listener.has_value()) << tinyrpc::to_string(listener.error());
    EXPECT_EQ(listener->family(), AF_INET6);
    EXPECT_EQ(listener->address().family(), AF_INET6);
    EXPECT_NE(listener->port(), 0U);

    // Read back through the same seam the listener set it through: what the kernel kept is
    // the policy, not what the code asked for.
    const tinyrpc::Expected<int> policy =
        tinyrpc::socket_option(listener->fd(), IPPROTO_IPV6, IPV6_V6ONLY);
    ASSERT_TRUE(policy.has_value()) << tinyrpc::to_string(policy.error());
    EXPECT_EQ(policy.value(), tinyrpc::SERVE_ONE_FAMILY);

    // The wildcard form is a listener too, and still one family: a dial to 127.0.0.1 on
    // that port has nothing to reach.
    auto any = tinyrpc::listen_tcp("::", 0, 4);
    ASSERT_TRUE(any.has_value()) << tinyrpc::to_string(any.error());
    EXPECT_EQ(any->family(), AF_INET6);
    EXPECT_NE(any->port(), 0U);
    EXPECT_FALSE(tinyrpc::connect_tcp("127.0.0.1", any->port(), 200).has_value());
}

// The dial side of the same story: a v6 listener is reached by a v6 literal, and the peer the
// accepted socket reports is the v6 loopback rather than a mapped v4 address.
TEST(SocketHelperTest, DialsAV6ListenerAndReportsItsPeer) {
    if (!tinyrpc::test::has_ipv6_loopback()) {
        GTEST_SKIP() << "this host cannot serve on the IPv6 loopback";
    }
    auto listener = tinyrpc::listen_tcp("::1", 0, 4);
    ASSERT_TRUE(listener.has_value()) << tinyrpc::to_string(listener.error());

    auto client = tinyrpc::connect_tcp("::1", listener->port(), 2000);
    ASSERT_TRUE(client.has_value()) << tinyrpc::to_string(client.error());
    // "connect returned" is the client's half of the handshake, not the moment the server side
    // became readable: the listener is non-blocking, and FreeBSD queues the accepted connection
    // a beat after the dialer sees success, so one accept() there reports EWOULDBLOCK as an I/O
    // error. Wait for the readiness the accept contract asks for, as the read below already does.
    ASSERT_GT(tinyrpc::wait_socket_ready(listener->fd(), true, false, 2000), 0);
    auto peer = listener->accept();
    ASSERT_TRUE(peer.has_value()) << tinyrpc::to_string(peer.error());

    EXPECT_EQ(tinyrpc::peer_text(peer->get()), "::1");
    const tinyrpc::Expected<int> family = tinyrpc::socket_family(peer->get());
    ASSERT_TRUE(family.has_value()) << tinyrpc::to_string(family.error());
    EXPECT_EQ(family.value(), AF_INET6);

    ASSERT_EQ(tinyrpc::test::send_bytes(client->get(), "hi", 2), 2);
    ASSERT_GT(tinyrpc::wait_socket_ready(peer->get(), true, false, 2000), 0);
    std::uint8_t buffer[8] = {0};
    bool closed = false;
    const tinyrpc::Expected<std::size_t> read =
        tinyrpc::read_available(peer->get(), buffer, sizeof(buffer), closed);
    ASSERT_TRUE(read.has_value()) << tinyrpc::to_string(read.error());
    EXPECT_EQ(read.value(), 2U);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(buffer), 2), "hi");
}

// The v4 wildcard still serves, and it stays v4: the two families do not quietly merge
// just because one of them can now be served.
TEST(SocketHelperTest, ServesTheV4WildcardAsBefore) {
    auto any = tinyrpc::listen_tcp("0.0.0.0", 0, 4);
    ASSERT_TRUE(any.has_value()) << tinyrpc::to_string(any.error());
    EXPECT_EQ(any->family(), AF_INET);
    EXPECT_NE(any->port(), 0U);
    EXPECT_TRUE(tinyrpc::connect_tcp("127.0.0.1", any->port(), 2000).has_value());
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
