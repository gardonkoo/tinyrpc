// AsyncLookup: name lookups off the loop, answers back on it. These cases use an injected
// lookup so none of them reaches a name server, and never wait on a real resolver timeout.

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/async_lookup.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/resolver.hpp"

namespace {

using namespace tinyrpc;
using tinyrpc::net::internal::AsyncLookup;
using tinyrpc::net::internal::IoDriverHolder;

constexpr auto kSettleWindow = std::chrono::seconds(10);

class AsyncLookupTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        holder_ = std::make_unique<IoDriverHolder>(reactor_);
        loop_ = std::thread([this] { (void)reactor_.run(); });
        // The id is taken from inside the loop: std::thread::get_id() can still be the
        // default id while the new thread has not begun to run, and comparing against that
        // would call a loop-side callback off-loop on a loaded machine.
        loop_thread_ = on_loop([] { return std::this_thread::get_id(); });
    }

    void TearDown() override {
        // Nothing may be left inside the lookup when it is torn down: the destructor joins
        // the workers, and a worker still blocked on the gate would never return.
        open_gate();
        if (lookup_ != nullptr) {
            (void)on_loop([this] {
                lookup_.reset();
                return 0;
            });
        }
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        holder_.reset();
    }

    template <typename Task>
    auto on_loop(Task task) -> decltype(task()) {
        using Result = decltype(task());
        std::promise<Result> promise;
        auto future = promise.get_future();
        reactor_.post([&promise, task]() mutable { promise.set_value(task()); });
        return future.get();
    }

    void install(AsyncLookup::LookupFn lookup = nullptr) {
        lookup_ = std::make_unique<AsyncLookup>(holder_->get(), answers_, std::move(lookup));
    }

    // Keeps every lookup that starts inside the gate until the case opens it.
    void block() { gate_open_.store(false); }

    void open_gate() { gate_open_.store(true); }

    // A lookup that records which thread ran it and answers with one loopback endpoint.
    AsyncLookup::LookupFn answering_lookup() {
        return [this](std::string_view /*host*/, std::uint16_t port) -> Expected<EndpointSet> {
            lookups_.fetch_add(1);
            resolver_thread_.store(std::this_thread::get_id());
            while (!gate_open_.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            EndpointSet endpoints;
            endpoints.push_back(Endpoint{"127.0.0.1", port});
            return endpoints;
        };
    }

    std::size_t pending() {
        return on_loop([this] { return lookup_->pending(); });
    }

    Expected<AsyncLookup::RequestId> start(std::string host, std::uint16_t port,
                                           AsyncLookup::Callback on_done) {
        return on_loop(
            [this, host = std::move(host), port, on_done = std::move(on_done)]() mutable {
                return lookup_->start(std::move(host), port, std::move(on_done));
            });
    }

    bool cancel(AsyncLookup::RequestId id) {
        return on_loop([this, id] { return lookup_->cancel(id); });
    }

    tinyrpc::DefaultReactor reactor_;
    std::unique_ptr<IoDriverHolder> holder_;
    std::unique_ptr<AsyncLookup> lookup_;
    Resolver answers_;
    std::thread loop_;
    std::thread::id loop_thread_;
    std::atomic<bool> gate_open_{true};
    std::atomic<std::size_t> lookups_{0};
    std::atomic<std::thread::id> resolver_thread_{};
};

// The lookup runs somewhere that is allowed to wait, and what comes back arrives on the
// loop with the answer the lookup produced.
TEST_F(AsyncLookupTest, ANameIsLookedUpOffTheLoopAndAnsweredOnIt) {
    install(answering_lookup());

    auto promise =
        std::make_shared<std::promise<std::pair<AsyncLookup::RequestId, Expected<EndpointSet>>>>();
    auto future = promise->get_future();
    std::atomic<std::thread::id> callback_thread{};

    const Expected<AsyncLookup::RequestId> started =
        start("example.test", 8080,
              [promise, &callback_thread](AsyncLookup::RequestId id, Expected<EndpointSet> answer) {
                  callback_thread.store(std::this_thread::get_id());
                  promise->set_value(std::make_pair(id, std::move(answer)));
              });
    ASSERT_TRUE(started.has_value());

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    std::pair<AsyncLookup::RequestId, Expected<EndpointSet>> delivered = future.get();
    EXPECT_EQ(delivered.first, started.value());
    EXPECT_EQ(callback_thread.load(), loop_thread_);
    EXPECT_NE(resolver_thread_.load(), loop_thread_);
    ASSERT_TRUE(delivered.second.has_value());
    ASSERT_EQ(delivered.second.value().size(), 1U);
    EXPECT_EQ(delivered.second.value()[0].address, "127.0.0.1");
    EXPECT_EQ(delivered.second.value()[0].port, 8080);
    EXPECT_EQ(pending(), 0U);
}

// One name costs one getaddrinfo however many callers are waiting for it, and every one of
// them gets the same answer.
TEST_F(AsyncLookupTest, TheSameNameIsLookedUpOnceHoweverManyWaitersAsk) {
    block();
    install(answering_lookup());

    // Read at run time inside the callbacks, so every compiler agrees it has to be captured.
    std::size_t kWaiterCount = 3;
    std::atomic<std::size_t> answered{0};
    std::atomic<std::size_t> succeed{0};
    auto all_done = std::make_shared<std::promise<void>>();
    auto all_done_future = all_done->get_future();

    for (std::size_t index = 0; index < kWaiterCount; ++index) {
        const Expected<AsyncLookup::RequestId> started =
            start("shared.test", 80,
                  [&answered, &succeed, all_done, kWaiterCount](AsyncLookup::RequestId,
                                                                Expected<EndpointSet> answer) {
                      if (answer.has_value()) {
                          succeed.fetch_add(1);
                      }
                      if (answered.fetch_add(1) + 1 == kWaiterCount) {
                          all_done->set_value();
                      }
                  });
        ASSERT_TRUE(started.has_value());
    }

    // The worker is inside the one lookup; a little more time must not make it a second one.
    for (const auto deadline = std::chrono::steady_clock::now() + kSettleWindow;
         lookups_.load() == 0 && std::chrono::steady_clock::now() < deadline;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(lookups_.load(), 1U);
    EXPECT_EQ(pending(), kWaiterCount);

    open_gate();
    ASSERT_EQ(all_done_future.wait_for(kSettleWindow), std::future_status::ready);
    EXPECT_EQ(lookups_.load(), 1U);
    EXPECT_EQ(succeed.load(), kWaiterCount);
    EXPECT_EQ(pending(), 0U);
}

// Cancelling one waiter ends only that waiter: the shared lookup keeps running for the
// others, and the cancelled callback is never called.
TEST_F(AsyncLookupTest, CancellingOneWaiterLeavesTheOtherAndTheLookupAlone) {
    block();
    install(answering_lookup());

    std::atomic<bool> cancelled_called{false};
    auto other_promise = std::make_shared<std::promise<bool>>();
    auto other_future = other_promise->get_future();

    const Expected<AsyncLookup::RequestId> first = start(
        "shared.test", 443, [&cancelled_called](AsyncLookup::RequestId, Expected<EndpointSet>) {
            cancelled_called.store(true);
        });
    ASSERT_TRUE(first.has_value());
    const Expected<AsyncLookup::RequestId> second = start(
        "shared.test", 443, [other_promise](AsyncLookup::RequestId, Expected<EndpointSet> answer) {
            other_promise->set_value(answer.has_value());
        });
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(pending(), 2U);

    EXPECT_TRUE(cancel(first.value()));
    EXPECT_FALSE(cancel(first.value()));
    EXPECT_EQ(pending(), 1U);

    open_gate();
    ASSERT_EQ(other_future.wait_for(kSettleWindow), std::future_status::ready);
    EXPECT_TRUE(other_future.get());
    EXPECT_EQ(lookups_.load(), 1U);
    EXPECT_EQ(pending(), 0U);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_FALSE(cancelled_called.load());
}

// A failed lookup is reported as it came back -- the caller decides what a missing name
// means, and nothing here turns one into an empty answer.
TEST_F(AsyncLookupTest, AFailedLookupComesBackWithItsError) {
    install([](std::string_view, std::uint16_t) -> Expected<EndpointSet> {
        return ErrorCode::NOT_FOUND;
    });

    auto promise = std::make_shared<std::promise<Expected<EndpointSet>>>();
    auto future = promise->get_future();
    const Expected<AsyncLookup::RequestId> started =
        start("missing.test", 80, [promise](AsyncLookup::RequestId, Expected<EndpointSet> answer) {
            promise->set_value(std::move(answer));
        });
    ASSERT_TRUE(started.has_value());

    ASSERT_EQ(future.wait_for(kSettleWindow), std::future_status::ready);
    const Expected<EndpointSet> answer = future.get();
    ASSERT_FALSE(answer.has_value());
    EXPECT_EQ(answer.error(), ErrorCode::NOT_FOUND);
    EXPECT_EQ(pending(), 0U);
}

// The pool has a floor and a ceiling: once every worker is busy and the queue is full, the
// next ask is refused at start() instead of waiting for a slot.
TEST_F(AsyncLookupTest, AFullQueueIsRefusedAtStart) {
    block();
    install(answering_lookup());

    std::vector<AsyncLookup::RequestId> accepted;
    std::atomic<std::size_t> answered{0};
    // Same reason as kWaiterCount: a plain value, captured rather than folded.
    std::size_t expected = DNS_RESOLVER_WORKERS + static_cast<std::size_t>(DNS_RESOLVER_QUEUE_MAX);
    auto all_done = std::make_shared<std::promise<void>>();
    auto all_done_future = all_done->get_future();

    // Two asks fill the two workers; wait until both are inside the lookup so the rest of
    // the asks meet a queue nobody is popping.
    for (std::size_t index = 0; index < DNS_RESOLVER_WORKERS; ++index) {
        const Expected<AsyncLookup::RequestId> started =
            start("name" + std::to_string(index) + ".test", 80,
                  [&answered, all_done, expected](AsyncLookup::RequestId, Expected<EndpointSet>) {
                      if (answered.fetch_add(1) + 1 == expected) {
                          all_done->set_value();
                      }
                  });
        ASSERT_TRUE(started.has_value());
        accepted.push_back(started.value());
    }
    for (const auto deadline = std::chrono::steady_clock::now() + kSettleWindow;
         lookups_.load() < DNS_RESOLVER_WORKERS && std::chrono::steady_clock::now() < deadline;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(lookups_.load(), static_cast<std::size_t>(DNS_RESOLVER_WORKERS));

    ErrorCode refusal = ErrorCode::OK;
    for (std::size_t index = DNS_RESOLVER_WORKERS; index < expected + 8; ++index) {
        const Expected<AsyncLookup::RequestId> started =
            start("name" + std::to_string(index) + ".test", 80,
                  [&answered, all_done, expected](AsyncLookup::RequestId, Expected<EndpointSet>) {
                      if (answered.fetch_add(1) + 1 == expected) {
                          all_done->set_value();
                      }
                  });
        if (!started.has_value()) {
            refusal = started.error();
            break;
        }
        accepted.push_back(started.value());
    }
    EXPECT_EQ(refusal, ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(accepted.size(), expected);
    EXPECT_EQ(pending(), expected);

    open_gate();
    ASSERT_EQ(all_done_future.wait_for(kSettleWindow), std::future_status::ready);
    EXPECT_EQ(pending(), 0U);
}

// Nothing starts for a request that makes no sense: no name, no port, no callback.
TEST_F(AsyncLookupTest, InvalidRequestsAreRefusedWithoutStartingAnything) {
    install(answering_lookup());
    const auto noop = [](AsyncLookup::RequestId, Expected<EndpointSet>) {};

    const Expected<AsyncLookup::RequestId> no_name = start("", 80, noop);
    EXPECT_FALSE(no_name.has_value());
    EXPECT_EQ(no_name.error(), ErrorCode::INVALID_ARGUMENT);

    const Expected<AsyncLookup::RequestId> no_port = start("example.test", 0, noop);
    EXPECT_FALSE(no_port.has_value());
    EXPECT_EQ(no_port.error(), ErrorCode::INVALID_ARGUMENT);

    const Expected<AsyncLookup::RequestId> no_callback = start("example.test", 80, nullptr);
    EXPECT_FALSE(no_callback.has_value());
    EXPECT_EQ(no_callback.error(), ErrorCode::INVALID_ARGUMENT);

    EXPECT_EQ(pending(), 0U);
    EXPECT_EQ(lookups_.load(), 0U);
}

}  // namespace