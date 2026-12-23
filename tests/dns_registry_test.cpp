// A registry that follows DNS: names are expanded to the addresses they answer with today,
// and a change in the answer reaches a subscriber as a normal delta. The resolver is
// injected, so the numbering and the failure paths are exercised without depending on what
// this machine's /etc/hosts happens to contain.
#include <gtest/gtest.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/registry/registry.hpp"

namespace {

using tinyrpc::Endpoint;
using tinyrpc::EndpointSet;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::registry::BackendNodeSpec;
using tinyrpc::registry::DnsRegistry;
using tinyrpc::registry::Registry;
using tinyrpc::registry::RegistryDelta;
using tinyrpc::registry::Subscription;

// A source table a test can change between polls. It never delivers deltas itself, which
// is exactly the shape DnsRegistry is meant to wrap: it polls, not listens.
class MutableRegistry final : public Registry {
public:
    void set(std::vector<BackendNodeSpec> table) {
        std::lock_guard<std::mutex> lock(mutex_);
        table_ = std::move(table);
    }

    Expected<std::vector<BackendNodeSpec>> snapshot() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return table_;
    }

    Expected<Subscription> watch(tinyrpc::registry::OnDelta /*on_delta*/) override {
        return Subscription{};
    }

private:
    mutable std::mutex mutex_;
    std::vector<BackendNodeSpec> table_;
};

BackendNodeSpec spec(std::string name, std::string host, std::uint16_t port,
                     std::uint32_t weight = 1) {
    BackendNodeSpec node;
    node.name = std::move(name);
    node.host = std::move(host);
    node.port = port;
    node.weight = weight;
    return node;
}

// One address behind one name keeps the plain name: the suffix is for telling replicas
// apart, and a single replica has no sibling to be told apart from.
TEST(DnsRegistryTest, KeepsTheNameForASingleAddress) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 3)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"10.0.0.1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 1U);
    EXPECT_EQ(snapshot->at(0).name, "alpha");
    EXPECT_EQ(snapshot->at(0).host, "10.0.0.1");
    EXPECT_EQ(snapshot->at(0).weight, 3U);
}

// Several addresses are several nodes, numbered and each carrying the source weight, because
// one name pointing at three machines is three replicas of the same service.
TEST(DnsRegistryTest, NumbersReplicasBehindOneName) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 2)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"10.0.0.1", port}, Endpoint{"10.0.0.2", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 2U);
    EXPECT_EQ(snapshot->at(0).name, "alpha#0");
    EXPECT_EQ(snapshot->at(0).host, "10.0.0.1");
    EXPECT_EQ(snapshot->at(0).weight, 2U);
    EXPECT_EQ(snapshot->at(1).name, "alpha#1");
    EXPECT_EQ(snapshot->at(1).host, "10.0.0.2");
}

// A literal passes through untouched: a deployment that pinned an address should not pay a
// lookup for it, and the node keeps the name the operator wrote.
TEST(DnsRegistryTest, PassesLiteralsThroughWithoutALookup) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("pinned", "10.1.2.3", 9100)});

    std::atomic<std::size_t> lookups{0};
    auto registry = DnsRegistry::open(
        source, 100, [&lookups](std::string_view, std::uint16_t) -> Expected<EndpointSet> {
            lookups.fetch_add(1);
            return EndpointSet{};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 1U);
    EXPECT_EQ(snapshot->at(0).name, "pinned");
    EXPECT_EQ(snapshot->at(0).host, "10.1.2.3");
    EXPECT_EQ(lookups.load(), 0U);
}

// One broken record must not take the rest of the table down with it, and the count says
// why the table is smaller than the source claims.
TEST(DnsRegistryTest, SkipsANameThatDoesNotResolve) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("good", "svc-good", 9000), spec("bad", "svc-bad", 9000)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view host, std::uint16_t) -> Expected<EndpointSet> {
            if (host == "svc-bad") {
                return ErrorCode::NOT_FOUND;
            }
            return EndpointSet{Endpoint{"10.0.0.1", 9000}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 1U);
    EXPECT_EQ(snapshot->at(0).name, "good");
    EXPECT_EQ(registry.value()->unresolved_name_count(), 1U);
}

// A v6 answer is an address this layer dials now, so it belongs in the table. Skipping it was
// the transport's limit, not the registry's opinion.
TEST(DnsRegistryTest, KeepsAV6Answer) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"::1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 1U);
    EXPECT_EQ(snapshot->at(0).name, "alpha");
    EXPECT_EQ(snapshot->at(0).host, "::1");
    EXPECT_EQ(registry.value()->unresolved_name_count(), 0U);
}

// Both families in one answer is two nodes, numbered so a call can say which one it landed on.
TEST(DnsRegistryTest, NumbersABothFamilyAnswerAsTwoNodes) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"10.0.0.1", port}, Endpoint{"::1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    ASSERT_EQ(snapshot->size(), 2U);
    EXPECT_EQ(snapshot->at(0).name, "alpha#0");
    EXPECT_EQ(snapshot->at(0).host, "10.0.0.1");
    EXPECT_EQ(snapshot->at(1).name, "alpha#1");
    EXPECT_EQ(snapshot->at(1).host, "::1");
    EXPECT_EQ(registry.value()->unresolved_name_count(), 0U);
}

// What is still skipped is an answer that is not an address at all: a name nobody could dial even
// with both families, counted as unresolved so the table says why the replica is missing.
TEST(DnsRegistryTest, SkipsAnAnswerThatIsNotAnAddress) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000)});

    auto registry = DnsRegistry::open(
        source, 100, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"svc-a.internal", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    EXPECT_TRUE(snapshot->empty());
    EXPECT_EQ(registry.value()->unresolved_name_count(), 1U);
}

// The reason this is a registry and not a one-shot expansion: a record that changes moves
// the client's pool, and it does so through the delta channel every other registry uses.
TEST(DnsRegistryTest, EmitsADeltaWhenTheAnswerChanges) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 1)});

    // Declared before the registry on purpose: a registry owns a polling thread that calls
    // back into these objects, and the destructor joins it. Declaration order is what makes
    // the join happen before the condition variable and the vector are destroyed.
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<RegistryDelta> deltas;

    auto registry = DnsRegistry::open(
        source, 40, [](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            return EndpointSet{Endpoint{"10.0.0.1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    auto subscription = registry.value()->watch([&](const RegistryDelta& delta) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            deltas.push_back(delta);
        }
        cv.notify_all();
    });
    ASSERT_TRUE(subscription.has_value()) << tinyrpc::to_string(subscription.error());

    // The smallest change the expansion can observe through the source: a weight edit.
    // The parsed table changes, the addresses do not, and that is exactly the `changed`
    // shape a subscriber already knows how to apply.
    source->set({spec("alpha", "svc-a", 9000, 2)});
    bool saw = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        saw = cv.wait_for(lock, std::chrono::milliseconds(500),
                          [&deltas] { return !deltas.empty(); });
    }
    EXPECT_TRUE(saw) << "no delta arrived after the source table changed";
    if (saw) {
        EXPECT_EQ(deltas.front().changed.size(), 1U);
        EXPECT_EQ(deltas.front().changed.front().weight, 2U);
    }
}

// The poll thread must not spend a resolver timeout inside getaddrinfo: one name whose name
// server is unreachable would hold up every other name's delta for as long as the lookup
// runs. Here the lookup for svc-a never comes back, and the change to the pinned row still
// arrives.
TEST(DnsRegistryTest, KeepsPublishingWhileOneLookupNeverReturns) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 1), spec("pinned", "10.1.2.3", 9100, 1)});

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool released = false;
    std::atomic<std::size_t> calls{0};

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<RegistryDelta> deltas;

    auto registry = DnsRegistry::open(
        source, 40, [&](std::string_view host, std::uint16_t port) -> Expected<EndpointSet> {
            // The first call is the prime inside open(); every later one parks, which is what
            // a name server that has stopped answering looks like from here.
            if (host == "svc-a" && calls.fetch_add(1) != 0) {
                std::unique_lock<std::mutex> lock(gate_mutex);
                gate_cv.wait(lock, [&released] { return released; });
            }
            return EndpointSet{Endpoint{"10.0.0.1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    auto subscription = registry.value()->watch([&](const RegistryDelta& delta) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            deltas.push_back(delta);
        }
        cv.notify_all();
    });
    ASSERT_TRUE(subscription.has_value()) << tinyrpc::to_string(subscription.error());

    // The only change the poll thread can see through a stuck lookup: the literal row's
    // weight. It has no lookup of its own, which is the point.
    source->set({spec("alpha", "svc-a", 9000, 1), spec("pinned", "10.1.2.3", 9100, 2)});
    bool saw = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        saw = cv.wait_for(lock, std::chrono::milliseconds(1000),
                          [&deltas] { return !deltas.empty(); });
    }
    // Released before the assertions: the registry joins the worker parked above, and a failed
    // expectation must not turn into a hang.
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        released = true;
    }
    gate_cv.notify_all();

    EXPECT_TRUE(saw) << "a stuck lookup stopped the poll thread from publishing";
    if (saw) {
        ASSERT_EQ(deltas.front().changed.size(), 1U);
        EXPECT_EQ(deltas.front().changed.front().name, "pinned");
        EXPECT_EQ(deltas.front().changed.front().weight, 2U);
    }
}

// A name that has not answered yet is not a name that left. Withdrawing its nodes would make
// a client retire every replica of a service because one lookup is slow and re-add them a poll
// later, which is exactly the churn the delta channel exists to avoid.
TEST(DnsRegistryTest, KeepsTheLastAnswerWhileANameHasNotAnsweredYet) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 1)});

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool released = false;
    std::atomic<std::size_t> calls{0};

    auto registry = DnsRegistry::open(
        source, 40, [&](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            if (calls.fetch_add(1) != 0) {
                std::unique_lock<std::mutex> lock(gate_mutex);
                gate_cv.wait(lock, [&released] { return released; });
            }
            return EndpointSet{Endpoint{"10.0.0.1", port}};
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    auto subscription = registry.value()->watch([](const RegistryDelta& /*delta*/) {});
    ASSERT_TRUE(subscription.has_value()) << tinyrpc::to_string(subscription.error());

    std::mutex quiet_mutex;
    std::condition_variable quiet;
    {
        std::unique_lock<std::mutex> lock(quiet_mutex);
        quiet.wait_for(lock, std::chrono::milliseconds(300));
    }

    const auto snapshot = registry.value()->snapshot();
    ASSERT_TRUE(snapshot.has_value()) << tinyrpc::to_string(snapshot.error());
    EXPECT_EQ(snapshot->size(), 1U);
    EXPECT_EQ(registry.value()->unresolved_name_count(), 0U);

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        released = true;
    }
    gate_cv.notify_all();
}

// The other half of that decision: a name that has stopped answering for long enough does
// leave the table, because keeping the last answer forever would keep a decommissioned replica
// in the pool forever. The count says why the table shrank.
TEST(DnsRegistryTest, DropsANameThatHasMissedEnoughLookups) {
    auto source = std::make_shared<MutableRegistry>();
    source->set({spec("alpha", "svc-a", 9000, 1)});

    std::atomic<std::size_t> calls{0};
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<RegistryDelta> deltas;

    auto registry = DnsRegistry::open(
        source, 40, [&calls](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
            if (calls.fetch_add(1) == 0) {
                return EndpointSet{Endpoint{"10.0.0.1", port}};
            }
            return ErrorCode::NOT_FOUND;
        });
    ASSERT_TRUE(registry.has_value()) << tinyrpc::to_string(registry.error());

    auto subscription = registry.value()->watch([&](const RegistryDelta& delta) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            deltas.push_back(delta);
        }
        cv.notify_all();
    });
    ASSERT_TRUE(subscription.has_value()) << tinyrpc::to_string(subscription.error());

    bool saw = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        saw = cv.wait_for(lock, std::chrono::milliseconds(2000),
                          [&deltas] { return !deltas.empty(); });
    }
    EXPECT_TRUE(saw) << "the name was never withdrawn after missing its polls";
    if (saw) {
        ASSERT_EQ(deltas.front().removed.size(), 1U);
        EXPECT_EQ(deltas.front().removed.front(), "alpha");
    }
    EXPECT_EQ(registry.value()->unresolved_name_count(), 1U);
}

}  // namespace
