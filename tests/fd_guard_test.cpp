#include "tinyrpc/util/fd_guard.hpp"

#include <utility>

#include <gtest/gtest.h>

#include "test_socket_compat.hpp"
#include "tinyrpc/net/socket.hpp"

namespace {

bool is_closed(tinyrpc::NativeSocket fd) {
#if defined(TINYRPC_IO_WINSOCK)
    int type = 0;
    int length = static_cast<int>(sizeof(type));
    return ::getsockopt(fd, SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&type), &length) ==
               ::tinyrpc::net::internal::NATIVE_SOCKET_ERROR &&
           ::WSAGetLastError() == WSAENOTSOCK;
#else
    errno = 0;
    return ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
#endif
}

struct SocketPair {
    SocketPair() { valid = tinyrpc::test::socket_pair(raw[0], raw[1]); }
    ~SocketPair() {
        tinyrpc::test::close_socket(raw[0]);
        tinyrpc::test::close_socket(raw[1]);
    }
    tinyrpc::NativeSocket raw[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    bool valid = false;
};

TEST(FdGuardTest, ClosesDescriptorOnScopeExit) {
    SocketPair pair;
    ASSERT_TRUE(pair.valid);
    const tinyrpc::NativeSocket write_end = pair.raw[1];

    {
        tinyrpc::FdGuard guard(write_end);
        EXPECT_TRUE(guard.valid());
        EXPECT_EQ(guard.get(), write_end);
        ASSERT_EQ(tinyrpc::test::send_bytes(guard.get(), "x", 1), 1);
    }

    EXPECT_TRUE(is_closed(write_end));

    ASSERT_GT(tinyrpc::wait_socket_ready(pair.raw[0], true, false, 2000), 0);
    char byte = 0;
    EXPECT_EQ(tinyrpc::test::recv_bytes(pair.raw[0], &byte, 1), 1);
    EXPECT_EQ(byte, 'x');
}

TEST(FdGuardTest, MoveTransfersOwnership) {
    SocketPair pair;
    ASSERT_TRUE(pair.valid);
    const tinyrpc::NativeSocket read_end = pair.raw[0];

    {
        tinyrpc::FdGuard first(read_end);
        tinyrpc::FdGuard second(std::move(first));
        EXPECT_FALSE(first.valid());  // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(second.get(), read_end);

        tinyrpc::FdGuard third;
        EXPECT_FALSE(third.valid());
        third = std::move(second);
        EXPECT_FALSE(second.valid());  // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(third.get(), read_end);
    }

    EXPECT_TRUE(is_closed(read_end));
}

TEST(FdGuardTest, ReleaseGivesUpOwnership) {
    SocketPair pair;
    ASSERT_TRUE(pair.valid);
    const tinyrpc::NativeSocket write_end = pair.raw[1];

    tinyrpc::NativeSocket released = tinyrpc::INVALID_NATIVE_SOCKET;
    {
        tinyrpc::FdGuard guard(write_end);
        released = guard.release();
        EXPECT_EQ(released, write_end);
        EXPECT_FALSE(guard.valid());
    }

    // The guard no longer owns the descriptor, so it must still be open.
    EXPECT_FALSE(is_closed(released));

    tinyrpc::FdGuard cleanup(released);
    cleanup.reset();
    EXPECT_TRUE(is_closed(released));
    EXPECT_FALSE(cleanup.valid());
}

TEST(FdGuardTest, ResetClosesPreviousDescriptor) {
    SocketPair pair;
    ASSERT_TRUE(pair.valid);
    const tinyrpc::NativeSocket read_end = pair.raw[0];
    const tinyrpc::NativeSocket write_end = pair.raw[1];

    {
        tinyrpc::FdGuard guard(read_end);
        guard.reset(write_end);
        EXPECT_EQ(guard.get(), write_end);
    }

    EXPECT_TRUE(is_closed(read_end));
    EXPECT_TRUE(is_closed(write_end));
}

}  // namespace
