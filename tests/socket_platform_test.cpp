#include <utility>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/internal/socket_error.hpp"
#include "tinyrpc/net/internal/winsock.hpp"
#include "tinyrpc/net/socket_handle.hpp"

#if defined(TINYRPC_IO_WINSOCK)
#include "tinyrpc/net/internal/winsock_headers.hpp"
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::SocketHandle;

TEST(SocketHandleTest, ClosesOwnedHandleOnDestructionAndSupportsMoveAndRelease) {
#if defined(TINYRPC_IO_WINSOCK)
    ASSERT_TRUE(::tinyrpc::net::internal::ensure_winsock().has_value());
    const tinyrpc::NativeSocket raw = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_NE(raw, INVALID_SOCKET);
#else
    int descriptors[2] = {-1, -1};
    ASSERT_EQ(::pipe(descriptors), 0);
    const tinyrpc::NativeSocket raw = descriptors[0];
    const int peer = descriptors[1];
#endif
    ASSERT_TRUE(tinyrpc::is_valid_native_socket(raw));

    {
        SocketHandle handle(raw);
        EXPECT_TRUE(handle.valid());
        EXPECT_EQ(handle.get(), raw);
        EXPECT_EQ(handle.native_handle(), raw);

        SocketHandle moved(std::move(handle));
        EXPECT_FALSE(
            handle.valid());  // NOLINT(bugprone-use-after-move) moved-from state is under test
        EXPECT_EQ(moved.get(), raw);
        EXPECT_EQ(moved.release(), raw);
        EXPECT_FALSE(moved.valid());

        moved.reset(raw);
        EXPECT_TRUE(moved.valid());
    }

#if defined(TINYRPC_IO_WINSOCK)
    int type = 0;
    int length = static_cast<int>(sizeof(type));
    EXPECT_EQ(::getsockopt(raw, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length),
              ::tinyrpc::net::internal::NATIVE_SOCKET_ERROR);
    EXPECT_EQ(::WSAGetLastError(), WSAENOTSOCK);
#else
    EXPECT_EQ(::fcntl(raw, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    (void)::close(peer);
#endif
}

TEST(SocketErrorTest, MapsPlatformErrorsToFrameworkCodes) {
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(0), ErrorCode::OK);

#if defined(TINYRPC_IO_WINSOCK)
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAEWOULDBLOCK), ErrorCode::WOULD_BLOCK);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAEINPROGRESS), ErrorCode::WOULD_BLOCK);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAEINTR), ErrorCode::IO_ERROR);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAECONNRESET),
              ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAENOTCONN),
              ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAETIMEDOUT),
              ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAEADDRINUSE), ErrorCode::ADDRESS_IN_USE);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAEINVAL), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(WSAENOBUFS),
              ErrorCode::RESOURCE_EXHAUSTED);
    ::WSASetLastError(WSAECONNABORTED);
    EXPECT_EQ(::tinyrpc::net::internal::last_socket_error(), WSAECONNABORTED);
    EXPECT_EQ(::tinyrpc::net::internal::last_socket_error_code(), ErrorCode::CONNECTION_CLOSED);
#else
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(EAGAIN), ErrorCode::WOULD_BLOCK);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(EINTR), ErrorCode::IO_ERROR);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(ECONNRESET), ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(ENOTCONN), ErrorCode::CONNECTION_CLOSED);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(ETIMEDOUT), ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(EADDRINUSE), ErrorCode::ADDRESS_IN_USE);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(EINVAL), ErrorCode::ADDRESS_INVALID);
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(ENOBUFS), ErrorCode::RESOURCE_EXHAUSTED);
    errno = ECONNABORTED;
    EXPECT_EQ(::tinyrpc::net::internal::last_socket_error(), ECONNABORTED);
    EXPECT_EQ(::tinyrpc::net::internal::last_socket_error_code(), ErrorCode::CONNECTION_CLOSED);
#endif
    EXPECT_EQ(::tinyrpc::net::internal::map_socket_error(999999), ErrorCode::SOCKET_IO_ERROR);
}

TEST(WinsockTest, EnsureWinsockIsIdempotentAndScopeOwnsStartup) {
    EXPECT_TRUE(::tinyrpc::net::internal::ensure_winsock().has_value());
    EXPECT_TRUE(::tinyrpc::net::internal::ensure_winsock().has_value());

    ::tinyrpc::net::internal::WinsockScope scope;
    ASSERT_TRUE(scope.open().has_value());
    ASSERT_TRUE(scope.open().has_value());
#if defined(TINYRPC_IO_WINSOCK)
    EXPECT_TRUE(scope.started());
    scope.reset();
    EXPECT_FALSE(scope.started());
#else
    EXPECT_FALSE(scope.started());
#endif
}

}  // namespace