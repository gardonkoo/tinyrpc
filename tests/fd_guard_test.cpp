#include "tinyrpc/util/fd_guard.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <utility>

#include <gtest/gtest.h>

namespace {

bool is_closed(int fd) {
    errno = 0;
    return ::fcntl(fd, F_GETFD) == -1 && errno == EBADF;
}

struct PipePair {
    PipePair() {
        const int result = ::pipe(raw);
        (void)result;
    }
    ~PipePair() {
        if (raw[0] >= 0) {
            ::close(raw[0]);
        }
        if (raw[1] >= 0) {
            ::close(raw[1]);
        }
    }
    int raw[2] = {-1, -1};
};

TEST(FdGuardTest, ClosesDescriptorOnScopeExit) {
    PipePair pipe_pair;
    ASSERT_GE(pipe_pair.raw[0], 0);
    ASSERT_GE(pipe_pair.raw[1], 0);
    const int write_end = pipe_pair.raw[1];

    {
        tinyrpc::FdGuard guard(write_end);
        EXPECT_TRUE(guard.valid());
        EXPECT_EQ(guard.get(), write_end);
        ASSERT_EQ(::write(guard.get(), "x", 1), 1);
    }

    EXPECT_TRUE(is_closed(write_end));

    char byte = 0;
    EXPECT_EQ(::read(pipe_pair.raw[0], &byte, 1), 1);
    EXPECT_EQ(byte, 'x');
}

TEST(FdGuardTest, MoveTransfersOwnership) {
    PipePair pipe_pair;
    const int read_end = pipe_pair.raw[0];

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
    PipePair pipe_pair;
    const int write_end = pipe_pair.raw[1];

    int released = -1;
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
    PipePair pipe_pair;
    const int read_end = pipe_pair.raw[0];
    const int write_end = pipe_pair.raw[1];

    {
        tinyrpc::FdGuard guard(read_end);
        guard.reset(write_end);
        EXPECT_EQ(guard.get(), write_end);
    }

    EXPECT_TRUE(is_closed(read_end));
    EXPECT_TRUE(is_closed(write_end));
}

}  // namespace
