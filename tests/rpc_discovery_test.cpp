// Discovery as the client uses it: a node added by name, a table that changes underneath
// a running client, and a removal that drains instead of dropping the calls already on
// the node.
#include "tinyrpc/rpc/rpc_client.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/load_balancer.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/registry/registry.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::registry::BackendNodeSpec;
using tinyrpc::registry::RegistryDelta;
using tinyrpc::rpc::RpcClient;
using tinyrpc::rpc::RpcServer;

// An echo backend on its own reactor thread: the point of these cases is the client's
// table, so the server only has to answer.
class EchoServer {
public:
    EchoServer() {
        EXPECT_TRUE(reactor_.open().has_value());
        EXPECT_TRUE(server_
                        .register_service("Echo",
                                          [](std::string_view method,
                                             tinyrpc::BufferView request) -> Expected<Buffer> {
                                              if (method != "Echo") {
                                                  return ErrorCode::METHOD_NOT_FOUND;
                                              }
                                              Buffer response;
                                              response.append(request);
                                              return response;
                                          })
                        .has_value());
        EXPECT_TRUE(server_.start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    ~EchoServer() {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_.stop();
    }

    EchoServer(const EchoServer&) = delete;
    EchoServer& operator=(const EchoServer&) = delete;

    std::uint16_t port() const noexcept { return server_.port(); }

private:
    DefaultReactor reactor_;
    RpcServer server_{reactor_};
    std::thread loop_;
};

// A registry the test drives by hand: snapshot() is the table it was built with, and
// push() is what a watch callback would receive from a real one.
class ScriptedRegistry final : public tinyrpc::registry::Registry {
public:
    explicit ScriptedRegistry(std::vector<BackendNodeSpec> nodes) : nodes_(std::move(nodes)) {}

    Expected<std::vector<BackendNodeSpec>> snapshot() const override { return nodes_; }

    Expected<tinyrpc::registry::Subscription> watch(tinyrpc::registry::OnDelta on_delta) override {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacks_.push_back(std::move(on_delta));
        return tinyrpc::registry::Subscription([this] {
            std::lock_guard<std::mutex> guard(mutex_);
            callbacks_.clear();
        });
    }

    void push(const RegistryDelta& delta) {
        std::vector<tinyrpc::registry::OnDelta> callbacks;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            callbacks = callbacks_;
        }
        for (const tinyrpc::registry::OnDelta& callback : callbacks) {
            callback(delta);
        }
    }

private:
    std::vector<BackendNodeSpec> nodes_;
    mutable std::mutex mutex_;
    std::vector<tinyrpc::registry::OnDelta> callbacks_;
};

BackendNodeSpec spec_of(std::string name, std::uint16_t port) {
    BackendNodeSpec spec;
    spec.name = std::move(name);
    spec.host = "127.0.0.1";
    spec.port = port;
    return spec;
}

BackendNodeSpec spec_of(std::string name, std::uint16_t port, std::string zone) {
    BackendNodeSpec spec = spec_of(std::move(name), port);
    spec.zone = std::move(zone);
    return spec;
}

Buffer payload_of(std::string_view text) {
    Buffer buffer;
    buffer.append(text);
    return buffer;
}

TEST(RpcDiscoveryTest, AddsOneNodePerAddressANameResolvesTo) {
    EchoServer server;
    RpcClient client;
    ASSERT_TRUE(client.add_node("echo", "localhost", server.port()).has_value());
    // localhost may answer with 127.0.0.1 and ::1; either way the node is dialable, which
    // is what the literal-only resolver could not promise.
    EXPECT_GE(client.node_count(), 1U);
    Buffer request = payload_of("hello");
    const Expected<Buffer> response = client.call("Echo", "Echo", request.view());
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    EXPECT_EQ(response.value().size(), request.size());
}

TEST(RpcDiscoveryTest, FollowsARegistryAndDrainsTheNodeItRemoved) {
    EchoServer first;
    EchoServer second;
    auto scripted = std::make_unique<ScriptedRegistry>(std::vector<BackendNodeSpec>{
        spec_of("first", first.port()), spec_of("second", second.port())});
    ScriptedRegistry* registry = scripted.get();

    RpcClient client;
    ASSERT_TRUE(client.set_registry(std::move(scripted)).has_value());
    EXPECT_EQ(client.node_count(), 2U);

    Buffer request = payload_of("before");
    ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());

    // The registry says "first" is gone. Nothing else changes, so every call after this
    // has to land on "second" -- and the channels the earlier call left behind have to be
    // closed rather than parked under a node nobody can select.
    RegistryDelta delta;
    delta.removed = {"first"};
    registry->push(delta);

    EXPECT_EQ(client.apply_registry_deltas(), 1U);
    EXPECT_EQ(client.node_count(), 1U);
    // The drained pool is destroyed as soon as its last channel is back, so after this
    // call no connection to the removed node exists: that is what live_connection_count()
    // reports.
    for (int attempt = 0; attempt < 20; ++attempt) {
        ASSERT_TRUE(client.call("Echo", "Echo", request.view()).has_value());
        (void)client.apply_registry_deltas();
        if (client.live_connection_count() <= 1U && client.draining_node_count() == 0U) {
            break;
        }
    }
    EXPECT_EQ(client.draining_node_count(), 0U);
    EXPECT_LE(client.live_connection_count(), 1U);
}

TEST(RpcDiscoveryTest, ApplyingAWeightChangeUpdatesTheNodeInPlace) {
    EchoServer first;
    auto scripted = std::make_unique<ScriptedRegistry>(
        std::vector<BackendNodeSpec>{spec_of("first", first.port())});
    ScriptedRegistry* registry = scripted.get();
    RpcClient client;
    ASSERT_TRUE(client.set_registry(std::move(scripted)).has_value());
    ASSERT_EQ(client.node_count(), 1U);
    EXPECT_EQ(client.balancer().node_at(0)->weight(), 1U);

    RegistryDelta delta;
    BackendNodeSpec changed = spec_of("first", first.port());
    changed.weight = 5;
    delta.changed = {changed};
    registry->push(delta);
    EXPECT_EQ(client.apply_registry_deltas(), 1U);
    // Weight is the only field a delta may change in place; a moved endpoint arrives as
    // removed + added because the pool is bound to an address.
    EXPECT_EQ(client.balancer().node_at(0)->weight(), 5U);
    EXPECT_EQ(client.node_count(), 1U);
}

TEST(RpcDiscoveryTest, TheTableDecidesTheZoneAndTheCallStaysInIt) {
    EchoServer local;
    EchoServer remote;

    RpcClient::Options options;
    options.zone.local_zone = "eu-west";
    RpcClient client(options);
    auto table = std::make_unique<ScriptedRegistry>(std::vector<BackendNodeSpec>{
        spec_of("local", local.port(), "eu-west"), spec_of("far", remote.port(), "us-east")});
    ASSERT_TRUE(client.set_registry(std::move(table)).has_value());

    // The zone a row declares is the zone the balancer holds, not a string the client kept
    // to itself: carrying it in the grammar is only worth anything if it lands on the node.
    std::vector<std::string> zones;
    for (std::size_t index = 0; index < client.node_count(); ++index) {
        zones.push_back(client.balancer().node_at(index)->zone());
    }
    ASSERT_EQ(zones.size(), 2U);
    EXPECT_EQ(zones[0], "eu-west");
    EXPECT_EQ(zones[1], "us-east");

    for (int attempt = 0; attempt < 4; ++attempt) {
        const Expected<tinyrpc::governance::BackendNode*> selected = client.balancer().select(0);
        ASSERT_TRUE(selected.has_value());
        EXPECT_EQ(selected.value()->name(), "local");
    }

    Buffer payload;
    payload.append(std::string_view("hi"));
    const Expected<Buffer> answered = client.call("Echo", "Echo", payload.view());
    ASSERT_TRUE(answered.has_value());
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(answered.value().data()),
                               answered.value().size()),
              "hi");
}

TEST(RpcDiscoveryTest, RefusesATableWithNothingDialableInIt) {
    auto scripted = std::make_unique<ScriptedRegistry>(std::vector<BackendNodeSpec>{});
    RpcClient client;
    EXPECT_EQ(client.set_registry(std::move(scripted)).error(), ErrorCode::NO_AVAILABLE_BACKEND);
    EXPECT_EQ(client.node_count(), 0U);
    EXPECT_EQ(client.set_registry(nullptr).error(), ErrorCode::INVALID_ARGUMENT);
}

TEST(RpcDiscoveryTest, ACallAfterEveryNodeWasRemovedSaysSo) {
    EchoServer first;
    auto scripted = std::make_unique<ScriptedRegistry>(
        std::vector<BackendNodeSpec>{spec_of("first", first.port())});
    ScriptedRegistry* registry = scripted.get();
    RpcClient client;
    ASSERT_TRUE(client.set_registry(std::move(scripted)).has_value());

    RegistryDelta delta;
    delta.removed = {"first"};
    registry->push(delta);
    EXPECT_EQ(client.apply_registry_deltas(), 1U);

    Buffer request = payload_of("nobody home");
    EXPECT_EQ(client.call("Echo", "Echo", request.view()).error(), ErrorCode::NO_AVAILABLE_BACKEND);
}

}  // namespace
