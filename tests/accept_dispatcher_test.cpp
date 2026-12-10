#include <gtest/gtest.h>

#include "tinyrpc/net/accept_dispatcher.hpp"

namespace {

using tinyrpc::net::AcceptDispatcher;

TEST(AcceptDispatcherTest, CyclesThroughReactors) {
    AcceptDispatcher dispatcher(3);
    EXPECT_EQ(dispatcher.reactor_count(), 3U);
    EXPECT_EQ(dispatcher.next(), 0U);
    EXPECT_EQ(dispatcher.next(), 1U);
    EXPECT_EQ(dispatcher.next(), 2U);
    EXPECT_EQ(dispatcher.next(), 0U);
    EXPECT_EQ(dispatcher.next(), 1U);
}

TEST(AcceptDispatcherTest, SingleReactorAlwaysReturnsZero) {
    AcceptDispatcher dispatcher(1);
    EXPECT_EQ(dispatcher.next(), 0U);
    EXPECT_EQ(dispatcher.next(), 0U);
    EXPECT_EQ(dispatcher.next(), 0U);
}

TEST(AcceptDispatcherTest, ResetRestartsAtFirstReactor) {
    AcceptDispatcher dispatcher(2);
    (void)dispatcher.next();
    (void)dispatcher.next();
    dispatcher.reset();
    EXPECT_EQ(dispatcher.next(), 0U);
}

TEST(AcceptDispatcherTest, ZeroReactorsFallsBackToOne) {
    AcceptDispatcher dispatcher(0);
    EXPECT_EQ(dispatcher.reactor_count(), 1U);
    EXPECT_EQ(dispatcher.next(), 0U);
}

}  // namespace
