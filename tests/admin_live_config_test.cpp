// A config POST and the traffic it governs, on one rig: the admin plane, the binder and the
// server the binder reaches are the objects a deployment actually runs. What each case asserts
// is a change in *served traffic* rather than in a stored value, because "the snapshot moved" and
// "the next call was admitted" are different claims and only the second one is the feature.
#include "test_socket_compat.hpp"
#include "tinyrpc/http/admin_server.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/identity_limiter.hpp"
#include "tinyrpc/governance/peer_limiter.hpp"
#include "tinyrpc/governance/runtime_config_binder.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/peer_limit.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::governance::bind;
using tinyrpc::governance::identity_limiter_entries;
using tinyrpc::governance::RuntimeConfigBinder;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::metrics::Registry;
using tinyrpc::rpc::peer_now_ms;
using tinyrpc::rpc::RpcChannel;
using tinyrpc::rpc::RpcServer;

std::string http_exchange(std::uint16_t port, std::string_view request) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port, 1000);
    if (!socket.has_value()) {
        return std::string();
    }
    std::size_t offset = 0;
    while (offset < request.size()) {
        const ssize_t sent =
            tinyrpc::test::send_bytes(socket->get(), request.data() + offset,
                                      request.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
        if (sent <= 0) {
            return std::string();
        }
        offset += static_cast<std::size_t>(sent);
    }
    std::string response;
    char chunk[1024];
    for (;;) {
        const ssize_t received = tinyrpc::test::recv_bytes(socket->get(), chunk, sizeof(chunk), 0);
        if (received > 0) {
            response.append(chunk, static_cast<std::size_t>(received));
            continue;
        }
        if (received == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            pollfd pending{};
            pending.fd = socket->get();
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 1000) <= 0) {
                break;
            }
            continue;
        }
        break;
    }
    return response;
}

// A real RPC server and a real admin plane, in the order a deployment starts them: the server
// first, because the binder has to be handed the limiter the server built. Teardown runs the
// reverse order, and each reactor stops before the object that owns its connections.
class LiveConfig {
public:
    LiveConfig() {
        RpcServer::Options options;
        // The peer bucket is out of the way, so anything shed below is shed by the identity
        // quota -- the one key this rig posts values for.
        options.peer_limit.rate_per_second = 1.0e6;
        options.peer_limit.burst = 1.0e6;
        options.use_identity_limit = true;
        options.identity_limit.rate_per_second = 1.0;
        options.identity_limit.burst = 2.0;
        server_ = std::make_unique<RpcServer>(server_reactor_, std::move(options));
    }

    ~LiveConfig() {
        // Both reactors are stopped and joined before the servers are: stopping an HttpServer
        // closes connections and clears the timer wheel those connections cancel into, so it is
        // only safe once the thread that dispatches them is gone. A stop() from the owning thread
        // while the reactor still serves the same connections is the race this order avoids.
        admin_reactor_.stop();
        if (admin_loop_.joinable()) {
            admin_loop_.join();
        }
        if (admin_ != nullptr) {
            admin_->stop();
        }
        server_reactor_.stop();
        if (server_loop_.joinable()) {
            server_loop_.join();
        }
        if (server_ != nullptr) {
            server_->stop();
        }
    }

    LiveConfig(const LiveConfig&) = delete;
    LiveConfig& operator=(const LiveConfig&) = delete;

    bool start() {
        if (!server_reactor_.open().has_value()) {
            return false;
        }
        const Expected<void> echo = server_->register_service(
            "Echo", [](std::string_view method, BufferView request) -> Expected<Buffer> {
                if (method != "Echo") {
                    return ErrorCode::METHOD_NOT_FOUND;
                }
                Buffer response;
                response.append(request);
                return response;
            });
        if (!echo.has_value()) {
            return false;
        }
        if (!server_->start("127.0.0.1", 0).has_value()) {
            return false;
        }
        server_loop_ = std::thread([this] { (void)server_reactor_.run(); });

        // The binder is built from the limiter the server installed, which is the whole point:
        // there is one bucket, and the admin plane posts into it.
        auto binder = std::make_shared<RuntimeConfigBinder>();
        bind(*binder, identity_limiter_entries(server_->identity_limiter()));
        AdminServerOptions admin_options;
        admin_options.auth_token = "s3cret";
        admin_options.config_binder = std::move(binder);
        if (!admin_reactor_.open().has_value()) {
            return false;
        }
        admin_ = std::make_unique<AdminServer>(admin_reactor_, registry_, admin_options);
        if (!admin_->start("127.0.0.1", 0).has_value()) {
            return false;
        }
        admin_loop_ = std::thread([this] { (void)admin_reactor_.run(); });
        return true;
    }

    std::uint16_t port() const { return server_->port(); }

    std::string post(std::string_view body) const {
        std::string request = "POST /admin/config HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
        request += body;
        return http_exchange(admin_->port(), request);
    }

private:
    DefaultReactor server_reactor_;
    DefaultReactor admin_reactor_;
    std::unique_ptr<RpcServer> server_;
    std::unique_ptr<AdminServer> admin_;
    Registry registry_;
    std::thread server_loop_;
    std::thread admin_loop_;
};

// One call on its own channel, so the per connection in-flight cap never enters these results.
Expected<Buffer> call(std::uint16_t port) {
    RpcChannel channel("127.0.0.1", port, 2000);
    const Buffer request;
    return channel.call("Echo", "Echo", request.view());
}

// The bucket refills on whole milliseconds, and a post can round-trip inside the single
// millisecond the refusal landed in -- in which case the very next call finds the raised bucket
// still empty and is shed for a limit that no longer exists. So the claim the post supports is
// "admission resumes without a restart", not "the next call is served": this polls the port
// until it does, and a limit that never lifts still fails the caller.
bool served_within(std::uint16_t port, std::uint64_t budget_ms) {
    const std::uint64_t deadline = peer_now_ms() + budget_ms;
    do {
        if (call(port).has_value()) {
            return true;
        }
    } while (peer_now_ms() < deadline);
    return false;
}

TEST(AdminLiveConfigTest, ARaisedQuotaIsServedWithoutARestart) {
    LiveConfig rig;
    ASSERT_TRUE(rig.start());

    // The bucket holds two tokens, so the third call is the one that proves the quota is live
    // before the post.
    EXPECT_TRUE(call(rig.port()).has_value());
    EXPECT_TRUE(call(rig.port()).has_value());
    const auto shed = call(rig.port());
    ASSERT_FALSE(shed.has_value());
    EXPECT_EQ(shed.error(), ErrorCode::RESOURCE_EXHAUSTED);

    const std::string posted = rig.post(
        "{\"rate_limiter.identity_rate_per_second\":1000000,"
        "\"rate_limiter.identity_burst\":1000000}");
    ASSERT_NE(posted.find("200"), std::string::npos) << posted;
    ASSERT_NE(posted.find("\"applied\":2"), std::string::npos) << posted;

    // Same server, same chain, same peer key. What changed is the bucket the post committed to,
    // which is why ten more calls now fit where one did not.
    ASSERT_TRUE(served_within(rig.port(), 2000)) << "the raised quota never admitted a call";
    for (int attempt = 0; attempt < 10; ++attempt) {
        const auto served = call(rig.port());
        ASSERT_TRUE(served.has_value())
            << "call " << attempt << ": " << std::string(tinyrpc::to_string(served.error()));
    }
}

TEST(AdminLiveConfigTest, ARejectedSnapshotLeavesTheLiveBucketWhereItWas) {
    LiveConfig rig;
    ASSERT_TRUE(rig.start());
    EXPECT_TRUE(call(rig.port()).has_value());
    EXPECT_TRUE(call(rig.port()).has_value());
    ASSERT_FALSE(call(rig.port()).has_value());

    // A burst that would admit everything, paired with a rate that is refused. The two keys are
    // in one body on purpose: a plane that applied as it parsed would raise the burst and then
    // fail, which is exactly the half-applied state the whole-body check exists to prevent.
    const std::string refused = rig.post(
        "{\"rate_limiter.identity_burst\":1000000,"
        "\"rate_limiter.identity_rate_per_second\":-1}");
    ASSERT_NE(refused.find("400"), std::string::npos) << refused;
    ASSERT_NE(refused.find("CONFIG_VALUE_OUT_OF_RANGE"), std::string::npos) << refused;

    const auto still_shed = call(rig.port());
    ASSERT_FALSE(still_shed.has_value())
        << "a refused snapshot must not have reached the bucket: the burst in it was huge";
    EXPECT_EQ(still_shed.error(), ErrorCode::RESOURCE_EXHAUSTED);
}

}  // namespace
