#include "tinyrpc/governance/load_balancer.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/expected.hpp"

// The load balancer is shared by every caller of one client, so the guarantees tested here are
// about concurrent use of one instance: a selection and its settlement may run on different
// threads, and the table may change under a thread that is selecting. Every test asserts a
// property that a missing lock or a non-atomic counter breaks as a wrong number, not as a crash,
// which is what makes it fail on a normal build; a data race that corrupts nothing observable
// still only shows up under a thread sanitizer.
namespace {

using tinyrpc::Expected;
using tinyrpc::governance::AttemptGuard;
using tinyrpc::governance::BackendNode;
using tinyrpc::governance::HealthPolicy;
using tinyrpc::governance::P2CLoadBalancer;

BackendNode make_node(const std::string& name, std::uint32_t weight = 1) {
    return BackendNode(name, "127.0.0.1", 9000, weight);
}

HealthPolicy lenient_policy() {
    HealthPolicy policy;
    policy.failure_threshold = 1000000;
    return policy;
}

// Sized so each case finishes in milliseconds while a lost update still shows up as a wrong total
// instead of as flakiness. They live at namespace scope so the worker lambdas read them without
// capturing: MSVC rejects an implicit capture of a function-local constexpr (C3493), and clang
// rejects a capture it does not need (-Wunused-lambda-capture).
constexpr int SETTLE_THREAD_COUNT = 8;
constexpr int SETTLE_ROUNDS = 500;
constexpr int SELECT_THREAD_COUNT = 4;
constexpr int SELECT_ROUNDS = 5000;
constexpr int FAILURE_THREAD_COUNT = 8;
constexpr int FAILURE_ROUNDS = 250;
constexpr int ACCOUNTING_THREAD_COUNT = 8;
constexpr int ACCOUNTING_ROUNDS = 500;

TEST(LoadBalancerConcurrencyTest, ClosesEveryAttemptFromEveryThread) {
    P2CLoadBalancer balancer(20261219, lenient_policy());
    for (int index = 0; index < 4; ++index) {
        ASSERT_TRUE(balancer.add_node(make_node("n" + std::to_string(index))).has_value());
    }

    std::atomic<std::uint64_t> settled{0};
    std::vector<std::thread> workers;
    workers.reserve(SETTLE_THREAD_COUNT);
    for (int worker = 0; worker < SETTLE_THREAD_COUNT; ++worker) {
        workers.emplace_back([&balancer, &settled, worker] {
            const std::uint64_t now_ms = 1000;
            for (int iteration = 0; iteration < SETTLE_ROUNDS; ++iteration) {
                Expected<BackendNode*> picked = balancer.select(now_ms);
                ASSERT_TRUE(picked.has_value());
                AttemptGuard attempt(&balancer, picked.value());
                // All three verdicts, so the count is closed by a report as well as by the
                // destructor. A guard that settled twice, or a node that lost a decrement to a
                // race, leaves a count behind that the leak check below sees.
                switch ((worker + iteration) % 3) {
                    case 0:
                        attempt.succeed();
                        break;
                    case 1:
                        attempt.fail(now_ms);
                        break;
                    default:
                        break;
                }
                settled.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    EXPECT_EQ(settled.load(std::memory_order_relaxed),
              static_cast<std::uint64_t>(SETTLE_THREAD_COUNT) *
                  static_cast<std::uint64_t>(SETTLE_ROUNDS));
    for (std::size_t index = 0; index < balancer.node_count(); ++index) {
        const BackendNode* node = balancer.node_at(index);
        ASSERT_NE(node, nullptr);
        EXPECT_EQ(node->inflight(), 0U) << node->name();
    }
}

TEST(LoadBalancerConcurrencyTest, SurvivesTableChangesWhileSelecting) {
    P2CLoadBalancer balancer(4242, lenient_policy());
    for (int index = 0; index < 4; ++index) {
        ASSERT_TRUE(balancer.add_node(make_node("base" + std::to_string(index))).has_value());
    }
    BackendNode* const first = balancer.node_at(0);
    BackendNode* const second = balancer.node_at(1);
    BackendNode* const resized = balancer.node_at(2);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(resized, nullptr);

    std::atomic<std::uint32_t> refusals{0};
    std::vector<std::thread> readers;
    readers.reserve(SELECT_THREAD_COUNT);
    for (int worker = 0; worker < SELECT_THREAD_COUNT; ++worker) {
        readers.emplace_back([&balancer, &refusals] {
            const std::uint64_t now_ms = 1000;
            for (int iteration = 0; iteration < SELECT_ROUNDS; ++iteration) {
                Expected<BackendNode*> picked = balancer.select(now_ms);
                if (!picked.has_value()) {
                    refusals.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                AttemptGuard attempt(&balancer, picked.value());
                attempt.abandon();
                (void)balancer.available_count(now_ms);
            }
        });
    }

    // The table moves while the readers walk it: two nodes leave, ten arrive, and a surviving
    // node is reweighted. Without the table lock a reader sees a half-applied retire -- a node
    // still listed after it started draining, or a size that does not match the entries.
    balancer.retire(first);
    balancer.retire(second);
    for (int index = 0; index < 10; ++index) {
        EXPECT_TRUE(balancer.add_node(make_node("late" + std::to_string(index))).has_value());
        resized->set_weight(static_cast<std::uint32_t>(1 + index));
    }
    for (std::thread& reader : readers) {
        reader.join();
    }

    EXPECT_EQ(refusals.load(std::memory_order_relaxed), 0U);
    EXPECT_EQ(balancer.node_count(), 12U);
    EXPECT_TRUE(first->draining());
    EXPECT_TRUE(second->draining());
    for (std::size_t index = 0; index < balancer.node_count(); ++index) {
        const BackendNode* node = balancer.node_at(index);
        ASSERT_NE(node, nullptr);
        EXPECT_FALSE(node->draining()) << node->name();
        EXPECT_EQ(node->inflight(), 0U) << node->name();
    }
}

TEST(LoadBalancerConcurrencyTest, CountsEveryFailureReportedConcurrently) {
    BackendNode node("solo", "127.0.0.1", 9000);
    const HealthPolicy policy = lenient_policy();

    std::vector<std::thread> workers;
    workers.reserve(FAILURE_THREAD_COUNT);
    for (int worker = 0; worker < FAILURE_THREAD_COUNT; ++worker) {
        workers.emplace_back([&node, &policy] {
            for (int iteration = 0; iteration < FAILURE_ROUNDS; ++iteration) {
                node.report_failure(1000, policy);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    // A load followed by a store loses whatever another thread wrote in between, so the total
    // comes up short. That is not just a cosmetic number: a node one failure short of the
    // threshold keeps taking traffic for as many failures as were lost.
    EXPECT_EQ(node.consecutive_failures(), static_cast<std::uint32_t>(FAILURE_THREAD_COUNT) *
                                               static_cast<std::uint32_t>(FAILURE_ROUNDS));
    EXPECT_FALSE(node.isolated());
}

TEST(LoadBalancerConcurrencyTest, KeepsAttemptAndLatencyAccountingUnderLoad) {
    BackendNode node("measured", "127.0.0.1", 9000);

    std::vector<std::thread> workers;
    workers.reserve(ACCOUNTING_THREAD_COUNT);
    for (int worker = 0; worker < ACCOUNTING_THREAD_COUNT; ++worker) {
        workers.emplace_back([&node] {
            for (int iteration = 0; iteration < ACCOUNTING_ROUNDS; ++iteration) {
                node.begin_attempt(1000 + static_cast<std::uint64_t>(iteration));
                node.observe_latency(200);
                node.end_attempt();
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }

    EXPECT_EQ(node.inflight(), 0U);
    EXPECT_GE(node.ewma_latency_us(), 190U);
    EXPECT_LE(node.ewma_latency_us(), 200U);
}

}  // namespace
