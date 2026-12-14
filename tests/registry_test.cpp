// The registry seam: what a snapshot contains, which deltas a change produces, and that
// dropping a subscription really stops the delivery. The file registry is the one
// implementation that runs a thread, so its lifetime rules are the point of half of these
// cases.
#include "tinyrpc/registry/registry.hpp"

#include <atomic>
// std::chrono is used below; registry.hpp brings it, for the reason spelled out in
// resolver_test.cpp.
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::registry::BackendNodeSpec;
using tinyrpc::registry::FileRegistry;
using tinyrpc::registry::RegistryDelta;
using tinyrpc::registry::StaticRegistry;
using tinyrpc::registry::Subscription;

BackendNodeSpec make_spec(std::string name, std::string host, std::uint16_t port,
                          std::uint32_t weight = 1) {
    BackendNodeSpec spec;
    spec.name = std::move(name);
    spec.host = std::move(host);
    spec.port = port;
    spec.weight = weight;
    return spec;
}

TEST(RegistryTest, AStaticTableAnswersWithWhatItWasBuiltFrom) {
    StaticRegistry registry(
        {make_spec("alpha", "127.0.0.1", 9000), make_spec("beta", "127.0.0.2", 9001, 2)});
    const tinyrpc::Expected<std::vector<BackendNodeSpec>> snapshot = registry.snapshot();
    ASSERT_TRUE(snapshot.has_value());
    ASSERT_EQ(snapshot.value().size(), 2U);
    EXPECT_EQ(snapshot.value()[0].name, "alpha");
    EXPECT_EQ(snapshot.value()[1].weight, 2U);

    // Nothing can change, so the handle is inert rather than an error, and it is valid:
    // a client that subscribes unconditionally must not have to branch on the kind of registry.
    tinyrpc::Expected<Subscription> subscription = registry.watch([](const RegistryDelta&) {});
    ASSERT_TRUE(subscription.has_value());
    EXPECT_FALSE(subscription.value().active());
}

TEST(RegistryTest, ReadsTheJsonShape) {
    const tinyrpc::Expected<std::vector<BackendNodeSpec>> parsed = FileRegistry::parse(
        R"({"nodes":[{"name":"alpha","host":"svc-a","port":9000},)"
        R"({"name":"beta","host":"10.0.0.2","port":9001,"weight":3,"zone":"eu-west"}]})");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed.value().size(), 2U);
    EXPECT_EQ(parsed.value()[0].host, "svc-a");
    EXPECT_EQ(parsed.value()[0].weight, 1U);
    // A row that says nothing about its zone declares none, rather than inheriting one.
    EXPECT_TRUE(parsed.value()[0].zone.empty());
    EXPECT_EQ(parsed.value()[1].port, 9001);
    EXPECT_EQ(parsed.value()[1].weight, 3U);
    EXPECT_EQ(parsed.value()[1].zone, "eu-west");
}

TEST(RegistryTest, AZoneChangeArrivesAsAPlacementChange) {
    const std::string path = ::testing::TempDir() + "/tinyrpc_registry_zone.ini";
    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\nzone = eu-west\n";
    }
    const tinyrpc::Expected<std::shared_ptr<FileRegistry>> opened = FileRegistry::open(path, 20);
    ASSERT_TRUE(opened.has_value());

    std::mutex mutex;
    std::vector<RegistryDelta> deltas;
    tinyrpc::Expected<Subscription> subscription =
        opened.value()->watch([&mutex, &deltas](const RegistryDelta& delta) {
            std::lock_guard<std::mutex> lock(mutex);
            deltas.push_back(delta);
        });
    ASSERT_TRUE(subscription.has_value());

    // The replica moves rack and not address, so the caller should see one placement change
    // and no node leaving the table: a node that left would take its pool with it.
    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\nzone = eu-central\n";
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool saw_move = false;
    while (std::chrono::steady_clock::now() < deadline && !saw_move) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> lock(mutex);
        for (const RegistryDelta& delta : deltas) {
            for (const BackendNodeSpec& spec : delta.changed) {
                if (spec.name == "alpha" && spec.zone == "eu-central") {
                    saw_move = true;
                    EXPECT_TRUE(delta.added.empty());
                    EXPECT_TRUE(delta.removed.empty());
                }
            }
        }
    }
    EXPECT_TRUE(saw_move);
}

TEST(RegistryTest, ReadsTheIniShape) {
    const tinyrpc::Expected<std::vector<BackendNodeSpec>> parsed = FileRegistry::parse(
        "[node.alpha]\nhost = svc-a\nport = 9000\n\n[node.beta]\nhost = 10.0.0.2\n"
        "port = 9001\nweight = 4\nzone = us-east\n");
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed.value().size(), 2U);
    EXPECT_EQ(parsed.value()[0].name, "alpha");
    EXPECT_EQ(parsed.value()[0].weight, 1U);
    EXPECT_TRUE(parsed.value()[0].zone.empty());
    EXPECT_EQ(parsed.value()[1].name, "beta");
    EXPECT_EQ(parsed.value()[1].weight, 4U);
    EXPECT_EQ(parsed.value()[1].zone, "us-east");
}

TEST(RegistryTest, RefusesADocumentItCannotTurnIntoNodes) {
    // Empty, and not a document at all.
    EXPECT_EQ(FileRegistry::parse("").error(), ErrorCode::CONFIG_PARSE_ERROR);
    EXPECT_EQ(FileRegistry::parse("   \n\t").error(), ErrorCode::CONFIG_PARSE_ERROR);
    // A node without a port is not dialable.
    EXPECT_EQ(FileRegistry::parse(R"({"nodes":[{"name":"a","host":"h"}]})").error(),
              ErrorCode::CONFIG_KEY_NOT_FOUND);
    // A port of zero, and a port past the range, are configuration mistakes.
    EXPECT_EQ(FileRegistry::parse(R"({"nodes":[{"name":"a","host":"h","port":0}]})").error(),
              ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    EXPECT_EQ(FileRegistry::parse(R"({"nodes":[{"name":"a","host":"h","port":70000}]})").error(),
              ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
    // A section that is not a node section says the file is not what it claims to be.
    EXPECT_EQ(FileRegistry::parse("[server]\nhost = h\nport = 1\n").error(),
              ErrorCode::CONFIG_PARSE_ERROR);
    // A zone is a label, and one that runs past the bound is a mistake in the table.
    const std::string long_zone(tinyrpc::REGISTRY_MAX_ZONE_LENGTH + 1, 'z');
    EXPECT_EQ(FileRegistry::parse(R"({"nodes":[{"name":"a","host":"h","port":1,"zone":")" +
                                  long_zone + R"("}]})")
                  .error(),
              ErrorCode::CONFIG_VALUE_OUT_OF_RANGE);
}

TEST(RegistryTest, AChangedFileArrivesAsADelta) {
    const std::string path = ::testing::TempDir() + "/tinyrpc_registry_delta.ini";
    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\n"
             << "[node.beta]\nhost = 127.0.0.2\nport = 9000\n";
    }
    const tinyrpc::Expected<std::shared_ptr<FileRegistry>> opened = FileRegistry::open(path, 20);
    ASSERT_TRUE(opened.has_value());

    std::mutex mutex;
    std::vector<RegistryDelta> deltas;
    tinyrpc::Expected<Subscription> subscription =
        opened.value()->watch([&mutex, &deltas](const RegistryDelta& delta) {
            std::lock_guard<std::mutex> lock(mutex);
            deltas.push_back(delta);
        });
    ASSERT_TRUE(subscription.has_value());

    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\n";
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool saw_removed = false;
    while (std::chrono::steady_clock::now() < deadline && !saw_removed) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> lock(mutex);
        for (const RegistryDelta& delta : deltas) {
            for (const std::string& name : delta.removed) {
                if (name == "beta") {
                    saw_removed = true;
                }
            }
        }
    }
    EXPECT_TRUE(saw_removed);
}

TEST(RegistryTest, DroppingTheSubscriptionStopsTheDelivery) {
    const std::string path = ::testing::TempDir() + "/tinyrpc_registry_lifetime.ini";
    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\n";
    }
    const tinyrpc::Expected<std::shared_ptr<FileRegistry>> opened = FileRegistry::open(path, 20);
    ASSERT_TRUE(opened.has_value());

    std::atomic<int> delivered{0};
    {
        tinyrpc::Expected<Subscription> subscription =
            opened.value()->watch([&delivered](const RegistryDelta&) { ++delivered; });
        ASSERT_TRUE(subscription.has_value());
        EXPECT_TRUE(subscription.value().active());
        subscription.value().reset();
        EXPECT_FALSE(subscription.value().active());
    }

    {
        std::ofstream file(path, std::ios::trunc);
        file << "[node.alpha]\nhost = 127.0.0.1\nport = 9000\n"
             << "[node.beta]\nhost = 127.0.0.2\nport = 9000\n";
    }
    // Two poll intervals with no watcher left: the registry thread may keep reading, but
    // it has no callback to deliver to.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(delivered.load(), 0);
}

TEST(RegistryTest, OpeningAMissingFileIsAnErrorAndNotAWatch) {
    EXPECT_EQ(FileRegistry::open(::testing::TempDir() + "/tinyrpc_no_such_registry.ini").error(),
              ErrorCode::NOT_FOUND);
    EXPECT_EQ(FileRegistry::open("").error(), ErrorCode::INVALID_ARGUMENT);
}

}  // namespace
