#include "tinyrpc/rpc/connection_pool.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::ConnectionPool;
using tinyrpc::rpc::ConnectionPoolOptions;
using tinyrpc::rpc::RpcServer;
using tinyrpc::rpc::SharedChannelPool;

class ConnectionPoolTest : public ::testing::Test {
protected:
    void SetUp() override {
        const Expected<void> echo = server_.register_service(
            "Echo", [](std::string_view method, tinyrpc::BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(std::string_view("pong:"));
                response.append(request);
                return response;
            });
        ASSERT_TRUE(echo.has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override { stop_server(); }

    // The loop belongs to this fixture, so the server is torn down from here in the one order the
    // core accepts: the loop is stopped and joined before the connections are cleared. stop()
    // clears them on the calling thread -- ConnectionManager::stop() is a reactor-thread call --
    // and clearing them while the loop was still dispatching the same connections was a
    // use-after-free the sanitizer legs caught.
    void stop_server() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    // A socket tells nobody when its peer goes away, so the test looks the way the client
    // does: it asks until the answer is there. The bound is a clock, not a retry count -- a
    // local close is reported in microseconds, and a test that waited forever would hang the
    // suite instead of failing it.
    static bool wait_until(const std::function<bool()>& what) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (what()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return what();
    }

    static Buffer payload(std::string_view text) {
        Buffer buffer;
        buffer.append(text);
        return buffer;
    }

    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

TEST_F(ConnectionPoolTest, ReusesIdleChannel) {
    ConnectionPool pool("127.0.0.1", server_.port());
    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value()) << std::string(tinyrpc::to_string(lease.error()));
        const Buffer request = payload("ping");
        const auto response = lease->call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
        EXPECT_EQ(response.value().to_string(), "pong:ping");
    }
    EXPECT_EQ(pool.live_count(), 1U);
    EXPECT_EQ(pool.idle_count(), 1U);
    EXPECT_EQ(pool.created_count(), 1U);

    {
        auto lease = pool.acquire(ConnectionPool::now_ms());
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("again");
        const auto response = lease->call("Echo", "Echo", request.view());
        ASSERT_TRUE(response.has_value());
        EXPECT_EQ(response.value().to_string(), "pong:again");
    }
    EXPECT_EQ(pool.created_count(), 1U);
    EXPECT_EQ(server_.request_count(), 2U);
}

TEST_F(ConnectionPoolTest, RejectsWhenNodeIsExhausted) {
    ConnectionPoolOptions options;
    options.max_connections = 1;
    ConnectionPool pool("127.0.0.1", server_.port(), options);

    auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value());
    const Buffer request = payload("first");
    ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
    const auto second = pool.acquire(0);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), ErrorCode::RESOURCE_EXHAUSTED);

    // Dropping the outstanding lease parks the connected channel for reuse.
    first = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(pool.live_count(), 1U);
    EXPECT_EQ(pool.idle_count(), 1U);
    const auto reused = pool.acquire(0);
    ASSERT_TRUE(reused.has_value());
    EXPECT_EQ(pool.created_count(), 1U);
}

TEST_F(ConnectionPoolTest, DropsExpiredIdleChannel) {
    ConnectionPoolOptions options;
    options.idle_timeout_ms = 1;
    ConnectionPool pool("127.0.0.1", server_.port(), options);

    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("first");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
    }
    ASSERT_EQ(pool.idle_count(), 1U);

    const std::uint64_t later = ConnectionPool::now_ms() + 100;
    {
        auto lease = pool.acquire(later);
        ASSERT_TRUE(lease.has_value());
    }
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(pool.created_count(), 2U);
}

TEST_F(ConnectionPoolTest, DropsDisconnectedChannel) {
    ConnectionPool pool("127.0.0.1", server_.port());
    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("first");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
        lease->channel()->close();
    }
    EXPECT_EQ(pool.idle_count(), 0U);
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(pool.live_count(), 0U);

    auto lease = pool.acquire(0);
    ASSERT_TRUE(lease.has_value());
    EXPECT_EQ(pool.created_count(), 2U);
}

TEST_F(ConnectionPoolTest, SharedBudgetCapsChannelsAcrossPools) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPool first_pool("127.0.0.1", server_.port());
    ConnectionPool second_pool("127.0.0.1", server_.port());
    ASSERT_TRUE(first_pool.set_budget(budget));
    ASSERT_TRUE(second_pool.set_budget(budget));

    {
        auto first = first_pool.acquire(0);
        ASSERT_TRUE(first.has_value());
        const Buffer request = payload("one");
        ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
        EXPECT_EQ(budget->live_count(), 1U);

        // The budget is full, so the second pool cannot open a channel even
        // though its own per-node cap is untouched.
        const auto second = second_pool.acquire(0);
        ASSERT_FALSE(second.has_value());
        EXPECT_EQ(second.error(), ErrorCode::RESOURCE_EXHAUSTED);
    }
    // Dropping the first lease parks it, so the budget is still held.
    EXPECT_EQ(budget->live_count(), 1U);

    // Closing the parked channel returns the slot to the budget.
    {
        auto reuse = first_pool.acquire(0);
        ASSERT_TRUE(reuse.has_value());
        reuse->channel()->close();
    }
    EXPECT_EQ(budget->live_count(), 0U);
    const auto second = second_pool.acquire(0);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(budget->live_count(), 1U);
}

TEST_F(ConnectionPoolTest, RefusalsAreCountedOnlyWhenTheBudgetIsTheReason) {
    // Two different caps can refuse a new channel, and an operator deciding whether to raise
    // the budget or to look at one node needs them apart. The budget keeps its own count so
    // that "refused_count() is zero" means the process wide cap was never the reason.
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPoolOptions tight;
    tight.max_connections = 1;
    ConnectionPool limited("127.0.0.1", server_.port(), tight);
    ConnectionPool shared("127.0.0.1", server_.port());
    ASSERT_TRUE(limited.set_budget(budget));
    ASSERT_TRUE(shared.set_budget(budget));
    EXPECT_EQ(budget->refused_count(), 0U);

    {
        auto first = limited.acquire(0);
        ASSERT_TRUE(first.has_value());
        // This pool is out of its own slots, which is not a budget refusal.
        const auto node_full = limited.acquire(0);
        ASSERT_FALSE(node_full.has_value());
        EXPECT_EQ(node_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(budget->refused_count(), 0U);

        // This one had a free node slot and was stopped by the shared budget.
        const auto process_full = shared.acquire(0);
        ASSERT_FALSE(process_full.has_value());
        EXPECT_EQ(process_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(budget->refused_count(), 1U);
    }
}

TEST_F(ConnectionPoolTest, BudgetCoversChannelsThatPredateIt) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(2);
    ConnectionPool pool("127.0.0.1", server_.port());
    auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value());
    const Buffer request = payload("ping");
    ASSERT_TRUE(first->call("Echo", "Echo", request.view()).has_value());
    EXPECT_EQ(budget->live_count(), 0U);

    // Attaching after the fact charges the channel that is already open, so the
    // budget and the pool never disagree about how many sockets are in use.
    ASSERT_TRUE(pool.set_budget(budget));
    EXPECT_EQ(budget->live_count(), 1U);

    // A second channel is charged as usual while the first is still leased.
    auto second = pool.acquire(0);
    ASSERT_TRUE(second.has_value());
    ASSERT_TRUE(second->call("Echo", "Echo", request.view()).has_value());
    ASSERT_EQ(pool.live_count(), 2U);
    EXPECT_EQ(budget->live_count(), 2U);

    // A budget too small for the channels already open is refused outright
    // instead of silently overcommitting.
    auto tiny = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    EXPECT_FALSE(pool.set_budget(tiny));
    EXPECT_EQ(tiny->live_count(), 0U);
    EXPECT_EQ(budget->live_count(), 2U);

    second = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
    first = Expected<tinyrpc::rpc::ConnectionLease>(ErrorCode::INTERNAL_ERROR);
}

TEST_F(ConnectionPoolTest, ReleasesBudgetWhenPoolDies) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(4);
    {
        ConnectionPool pool("127.0.0.1", server_.port());
        ASSERT_TRUE(pool.set_budget(budget));
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value());
        const Buffer request = payload("one");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
        EXPECT_EQ(budget->live_count(), 1U);
    }
    EXPECT_EQ(budget->live_count(), 0U);
}

// A unary call does not need a connection to itself, so the pool lends the channel it already
// has instead of opening one per call. What this checks is the identity, not a count: the
// second caller seeing the same object is what makes the connection shared.
TEST_F(ConnectionPoolTest, LendsTheSameChannelBeforeTheFirstIsGivenBack) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("ping");

    const auto first = pool.acquire(0);
    ASSERT_TRUE(first.has_value()) << std::string(tinyrpc::to_string(first.error()));
    ASSERT_TRUE(first.value()->call("Echo", "Echo", request.view()).has_value());

    const auto second = pool.acquire(0);
    ASSERT_TRUE(second.has_value()) << std::string(tinyrpc::to_string(second.error()));
    EXPECT_EQ(first.value().get(), second.value().get());
    EXPECT_EQ(pool.created_count(), 1U);
    EXPECT_EQ(pool.live_count(), 1U);

    const auto answer = second.value()->call("Echo", "Echo", request.view());
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(answer.value().to_string(), "pong:ping");
}

// The pool keeps its own reference, so a channel stays warm after the caller lets go and the
// next call costs no handshake. That is the whole point of sharing rather than leasing.
TEST_F(ConnectionPoolTest, KeepsTheChannelWarmAfterTheCallerLetsGo) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("warm");

    tinyrpc::rpc::RpcChannel* borrowed = nullptr;
    {
        const auto channel = pool.acquire(0);
        ASSERT_TRUE(channel.has_value()) << std::string(tinyrpc::to_string(channel.error()));
        borrowed = channel.value().get();
        ASSERT_TRUE(channel.value()->call("Echo", "Echo", request.view()).has_value());
    }

    const auto again = pool.acquire(0);
    ASSERT_TRUE(again.has_value()) << std::string(tinyrpc::to_string(again.error()));
    EXPECT_EQ(again.value().get(), borrowed);
    EXPECT_EQ(pool.created_count(), 1U);
}

// Draining lets go of every channel no call is on and refuses new loans; the connection is
// closed rather than left to a node nobody can select any more.
TEST_F(ConnectionPoolTest, DrainsToNothingOnceNoCallIsOnAChannel) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    const Buffer request = payload("drain");
    {
        const auto channel = pool.acquire(0);
        ASSERT_TRUE(channel.has_value()) << std::string(tinyrpc::to_string(channel.error()));
        ASSERT_TRUE(channel.value()->call("Echo", "Echo", request.view()).has_value());
    }
    EXPECT_EQ(pool.live_count(), 1U);

    pool.begin_drain();
    EXPECT_EQ(pool.live_count(), 0U);
    EXPECT_EQ(pool.acquire(0).error(), ErrorCode::CONNECTION_CLOSED);
}

// A parked socket whose peer closed is not lent again. Nothing on this side closes it, so a
// call that borrowed it would write successfully and then wait out its whole deadline for an
// answer the peer will never send: one peek before the loan turns that round trip into a
// dropped channel and a fresh dial.
TEST_F(ConnectionPoolTest, DropsAParkedChannelThePeerClosed) {
    ConnectionPool pool("127.0.0.1", server_.port());
    tinyrpc::rpc::RpcChannel* parked = nullptr;
    {
        auto lease = pool.acquire(0);
        ASSERT_TRUE(lease.has_value()) << std::string(tinyrpc::to_string(lease.error()));
        const Buffer request = payload("first");
        ASSERT_TRUE(lease->call("Echo", "Echo", request.view()).has_value());
        // The pool owns the channel the moment the lease goes; the pointer is how this case
        // watches the socket it parked, and nothing else touches the pool meanwhile.
        parked = lease->channel();
    }
    ASSERT_NE(parked, nullptr);
    ASSERT_EQ(pool.idle_count(), 1U);

    // The server goes away, which closes the socket it accepted.
    stop_server();
    ASSERT_TRUE(wait_until([parked] { return parked->peer_closed(); }))
        << "the parked socket never reported its peer gone";

    auto lease = pool.acquire(0);
    ASSERT_TRUE(lease.has_value()) << std::string(tinyrpc::to_string(lease.error()));
    EXPECT_EQ(pool.dropped_count(), 1U) << "the dead socket is a drop, not an ageing";
    EXPECT_EQ(pool.created_count(), 2U) << "the lease is a channel that can still reach a peer";
    EXPECT_EQ(pool.idle_count(), 0U);
}

// The shared pool makes the same promise about a channel nothing is riding. A channel with calls
// on it is left alone: those calls are what will report the peer, and probing a channel in use
// would put a syscall in front of every call a busy client makes.
TEST_F(ConnectionPoolTest, DropsASharedChannelThePeerClosed) {
    tinyrpc::rpc::SharedChannelPool pool("127.0.0.1", server_.port());
    std::shared_ptr<tinyrpc::rpc::RpcChannel> parked;
    {
        const auto lent = pool.acquire(0);
        ASSERT_TRUE(lent.has_value()) << std::string(tinyrpc::to_string(lent.error()));
        parked = lent.value().channel();
        const Buffer request = payload("first");
        ASSERT_TRUE(parked->call("Echo", "Echo", request.view()).has_value());
    }
    ASSERT_EQ(pool.live_count(), 1U);
    ASSERT_EQ(pool.busy_count(), 0U);

    stop_server();
    ASSERT_TRUE(wait_until([&parked] { return parked->peer_closed(); }));

    const auto lent = pool.acquire(0);
    ASSERT_TRUE(lent.has_value()) << std::string(tinyrpc::to_string(lent.error()));
    EXPECT_NE(lent.value().channel(), parked) << "a socket whose peer is gone is not lent again";
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(pool.created_count(), 2U);
}

// A loan is a reserved slot, not a reading of how many calls are already submitted. Every caller
// in this burst arrives before any of them has sent anything, so a count of submissions says the
// channel is idle to all of them; the pool counts the promises it has made instead and stops at
// the channel's ceiling. Before, the 65th caller was handed the same idle channel and only found
// out inside the channel, as a refusal the pool had already promised away.
TEST_F(ConnectionPoolTest, StopsAtTheCeilingInsteadOfOverpromising) {
    ConnectionPoolOptions options;
    options.max_connections = 1;
    SharedChannelPool pool("127.0.0.1", server_.port(), options);

    std::vector<SharedChannelPool::Loan> held;
    held.reserve(tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION);
    for (std::size_t index = 0; index < tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION; ++index) {
        auto loan = pool.acquire(0);
        ASSERT_TRUE(loan.has_value()) << std::string(tinyrpc::to_string(loan.error()));
        held.push_back(std::move(loan.value()));
    }

    const auto beyond = pool.acquire(0);
    ASSERT_FALSE(beyond.has_value()) << "a slot that is promised is not promised twice";
    EXPECT_EQ(beyond.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(pool.created_count(), 1U) << "the ceiling is slots on a channel, not a fresh dial";

    held.pop_back();
    const auto again = pool.acquire(0);
    ASSERT_TRUE(again.has_value()) << std::string(tinyrpc::to_string(again.error()));
    EXPECT_EQ(again.value().get(), held.front().get()) << "the slot that came back is the one "
                                                          "handed out";
    EXPECT_EQ(pool.created_count(), 1U);
}

// The reservation is taken under the pool's lock, so a burst that arrives at once cannot be told
// the same slot twice. Eight threads asking ten times each are given exactly the channel's ceiling
// of loans between them -- not one more, which would be the same slot promised twice, and not one
// fewer -- and the node has only the one socket to give.
TEST_F(ConnectionPoolTest, HandsOutExactlyTheCeilingToABurst) {
    ConnectionPoolOptions options;
    options.max_connections = 1;
    SharedChannelPool pool("127.0.0.1", server_.port(), options);

    constexpr std::size_t kThreads = 8;
    static constexpr std::size_t kAsks = 10;
    std::mutex held_mutex;
    std::vector<SharedChannelPool::Loan> held;
    std::atomic<std::size_t> refused{0};

    std::vector<std::thread> burst;
    burst.reserve(kThreads);
    for (std::size_t index = 0; index < kThreads; ++index) {
        burst.emplace_back([&pool, &held, &held_mutex, &refused] {
            for (std::size_t ask = 0; ask < kAsks; ++ask) {
                auto loan = pool.acquire(0);
                if (!loan) {
                    EXPECT_EQ(loan.error(), ErrorCode::RESOURCE_EXHAUSTED);
                    ++refused;
                    continue;
                }
                std::lock_guard<std::mutex> lock(held_mutex);
                held.push_back(std::move(loan.value()));
            }
        });
    }
    for (std::thread& thread : burst) {
        thread.join();
    }

    EXPECT_EQ(held.size(), tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION);
    EXPECT_EQ(refused.load(), kThreads * kAsks - tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION);
    EXPECT_EQ(pool.created_count(), 1U) << "the refused asks are slots, not sockets";
}

// A channel with a loan on it is not the pool's to drop. Without that rule a borrower that took a
// slot a moment ago could be swept as idle -- it has not even dialled, so it looks idle -- and the
// budget unit for a socket still in use would go back to the process, letting another node open a
// connection the process has already accounted for. The sweep is pushed far past the timeout on
// purpose: what keeps the entry is the loan, not the clock.
TEST_F(ConnectionPoolTest, KeepsALentChannelThroughASweep) {
    ConnectionPoolOptions options;
    options.idle_timeout_ms = 1;
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(2);
    SharedChannelPool pool("127.0.0.1", server_.port(), options);
    ASSERT_TRUE(pool.set_budget(budget));

    auto loan = pool.acquire(SharedChannelPool::now_ms());
    ASSERT_TRUE(loan.has_value()) << std::string(tinyrpc::to_string(loan.error()));
    EXPECT_EQ(pool.busy_count(), 1U);

    const std::uint64_t much_later = SharedChannelPool::now_ms() + 1000000;
    pool.sweep(much_later);
    EXPECT_EQ(pool.live_count(), 1U) << "a loan holds the entry against the sweep";
    EXPECT_EQ(pool.dropped_count(), 0U);
    EXPECT_EQ(budget->live_count(), 1U) << "a socket in use keeps its budget unit";

    loan.value().reset();
    EXPECT_EQ(pool.busy_count(), 0U);
    pool.sweep(SharedChannelPool::now_ms() + 1000000);
    EXPECT_EQ(pool.live_count(), 0U) << "the entry the last loan left is reaped by the next sweep";
    EXPECT_EQ(pool.dropped_count(), 1U);
    EXPECT_EQ(budget->live_count(), 0U);
}

// Every slot taken is a reason to open the next socket, not a reason to refuse. A node allowed two
// connections has to be able to reach the second one once the first is full, or a client with more
// concurrent calls than one channel can carry would be turned away with capacity left unused.
TEST_F(ConnectionPoolTest, OpensTheNextConnectionWhenEverySlotIsLent) {
    ConnectionPoolOptions options;
    options.max_connections = 2;
    SharedChannelPool pool("127.0.0.1", server_.port(), options);

    std::vector<SharedChannelPool::Loan> held;
    held.reserve(tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION);
    for (std::size_t index = 0; index < tinyrpc::CLIENT_MAX_INFLIGHT_PER_CONNECTION; ++index) {
        auto loan = pool.acquire(0);
        ASSERT_TRUE(loan.has_value()) << std::string(tinyrpc::to_string(loan.error()));
        held.push_back(std::move(loan.value()));
    }
    ASSERT_EQ(pool.created_count(), 1U);

    const auto next = pool.acquire(0);
    ASSERT_TRUE(next.has_value()) << std::string(tinyrpc::to_string(next.error()));
    EXPECT_EQ(pool.created_count(), 2U);
    EXPECT_EQ(pool.live_count(), 2U);
    EXPECT_NE(next.value().get(), held.front().get())
        << "the second socket is a different channel, not the full one handed out again";
}

// The budget counts refusals, but it counts them for the process: the pool that was refused and
// the pool that would have been refused read the same on it. Which node to look at is the question
// an operator actually has, so each pool keeps the refusals the ceiling made for it, and keeps
// them apart from the ones its own cap made.
TEST_F(ConnectionPoolTest, CountsTheRefusalsTheBudgetMadeForOnePool) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPoolOptions tight;
    tight.max_connections = 1;
    ConnectionPool busy("127.0.0.1", server_.port());
    ConnectionPool tight_pool("127.0.0.1", server_.port(), tight);
    ConnectionPool idle("127.0.0.1", server_.port());
    ASSERT_TRUE(busy.set_budget(budget));
    ASSERT_TRUE(idle.set_budget(budget));

    auto held = busy.acquire(0);
    ASSERT_TRUE(held.has_value());

    // Out of its own slots and attached to no budget: a refusal that is nobody else's.
    auto tight_first = tight_pool.acquire(0);
    ASSERT_TRUE(tight_first.has_value());
    const auto node_full = tight_pool.acquire(0);
    ASSERT_FALSE(node_full.has_value());
    EXPECT_EQ(node_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(tight_pool.budget_refusals(), 0U);

    // A free slot and a spent ceiling: the budget refused, and the count names this pool.
    const auto process_full = idle.acquire(0);
    ASSERT_FALSE(process_full.has_value());
    EXPECT_EQ(process_full.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(idle.budget_refusals(), 1U);
    EXPECT_EQ(busy.budget_refusals(), 0U) << "the pool holding the only channel was not refused";
    EXPECT_EQ(tight_pool.budget_refusals(), 0U);
    EXPECT_EQ(budget->refused_count(), 1U);
    EXPECT_EQ(busy.live_count(), 1U) << "a refusal elsewhere takes nothing from a live channel";
}

// The shared pool charges the same ceiling, and this is the count the client publishes per node:
// a node whose unary calls were refused says so itself, without opening anything for the try.
TEST_F(ConnectionPoolTest, CountsTheRefusalsTheBudgetMadeForTheSharedPool) {
    auto budget = std::make_shared<tinyrpc::rpc::ConnectionBudget>(1);
    ConnectionPoolOptions options;
    ConnectionPool holder("127.0.0.1", server_.port());
    SharedChannelPool pool("127.0.0.1", server_.port(), options);
    ASSERT_TRUE(holder.set_budget(budget));
    ASSERT_TRUE(pool.set_budget(budget));
    EXPECT_EQ(pool.budget_refusals(), 0U);

    auto lease = holder.acquire(0);
    ASSERT_TRUE(lease.has_value());

    const auto refused = pool.acquire(0);
    ASSERT_FALSE(refused.has_value()) << "the ceiling was spent by the other pool";
    EXPECT_EQ(refused.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(pool.budget_refusals(), 1U);
    EXPECT_EQ(pool.created_count(), 0U) << "nothing was opened for the channel it was refused";
    EXPECT_EQ(budget->refused_count(), 1U);
}

}  // namespace
