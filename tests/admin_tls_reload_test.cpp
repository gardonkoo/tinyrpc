// POST /admin/tls/reload: the manual half of the rotation story. `tls_reloader_test.cpp` proves the
// timer ticks on its own; this proves an operator can ask for the same thing, and that the answer
// distinguishes "the files are loadable" from "they are not" instead of reporting success either
// way -- a reload endpoint that always says yes is worse than no endpoint, because it turns a
// rotated-but-broken chain into a mystery three hours later.

#include "gtest/gtest.h"

#include "test_socket_compat.hpp"
#include "tls_fixture.hpp"

#include <cerrno>  // IWYU pragma: keep

#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/admin_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/registry.hpp"

namespace {

using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::audit::Record;
using tinyrpc::http::AdminServer;
using tinyrpc::http::AdminServerOptions;
using tinyrpc::metrics::Registry;
using tinyrpc::test::CertificateFiles;
using tinyrpc::test::kCertificate;
using tinyrpc::tls::Assembly;
using tinyrpc::tls::make_assembly;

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

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

// Rewrites a file the fixture owns, so one test can make the material unloadable and put it back.
bool write_file(const std::string& path, std::string_view text) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return false;
    }
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return file.good();
}

class AdminTlsReloadTest : public ::testing::Test {
protected:
    void SetUp() override {
        AdminServerOptions options;
        options.auth_token = "s3cret";
        const tinyrpc::Expected<Assembly> loaded =
            make_assembly(tinyrpc::test::server_settings(provider_, files_));
        ASSERT_TRUE(loaded.has_value()) << tinyrpc::to_string(loaded.error());
        Assembly assembly = loaded.value();  // mutable: the hook re-reads through it
        ASSERT_TRUE(assembly.enabled()) << "the fixture chain did not load";
        // The wiring an application writes: the plane is told what to report and given the verb.
        options.tls_reload.enabled = assembly.enabled();
        options.tls_reload.provider = assembly.settings().provider;
        options.tls_reload.reload = [assembly]() mutable { return assembly.reload_from_files(); };
        ASSERT_TRUE(reactor_.open().has_value());
        admin_ = std::make_unique<AdminServer>(reactor_, registry_, options);
        ASSERT_TRUE(admin_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        admin_->stop();
    }

    std::string get(std::string_view target) const {
        std::string request = "GET ";
        request += target;
        request += " HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n";
        return http_exchange(admin_->port(), request);
    }

    std::string post(std::string_view target,
                     std::string_view authorization = "Bearer s3cret") const {
        std::string request = "POST ";
        request += target;
        request += " HTTP/1.0\r\n";
        if (!authorization.empty()) {
            request += "Authorization: ";
            request += authorization;
            request += "\r\n";
        }
        request += "Content-Length: 0\r\n\r\n";
        return http_exchange(admin_->port(), request);
    }

    const std::string provider_ = std::string(first_provider());
    CertificateFiles files_;
    DefaultReactor reactor_;
    Registry registry_;
    std::unique_ptr<AdminServer> admin_;
    std::thread loop_;
};

TEST_F(AdminTlsReloadTest, AnswersWhetherTheFilesStillLoad) {
    if (provider_.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    const std::string loaded = post("/admin/tls/reload");
    ASSERT_NE(loaded.find("200 OK"), std::string::npos) << loaded;
    EXPECT_NE(loaded.find("\"reloaded\":true"), std::string::npos) << loaded;
    EXPECT_NE(loaded.find("\"tls\":true"), std::string::npos) << loaded;
    EXPECT_NE(loaded.find("\"provider\":\"" + provider_ + "\""), std::string::npos) << loaded;

    // A file that parses as PEM but is not a certificate: the provider refuses it, and the answer
    // has to say so. The listener is still up -- the old engine was never replaced -- so the same
    // socket answers, which is the property the route exists to demonstrate.
    ASSERT_TRUE(write_file(files_.certificate(),
                           "-----BEGIN CERTIFICATE-----\nbm90IGEgY2VydGlmaWNhdGU=\n"
                           "-----END CERTIFICATE-----\n"));
    const std::string refused = post("/admin/tls/reload");
    EXPECT_NE(refused.find("500 Internal Server Error"), std::string::npos) << refused;
    EXPECT_NE(refused.find("\"reloaded\":false"), std::string::npos) << refused;
    EXPECT_NE(refused.find("\"error\":\"INVALID_ARGUMENT\""), std::string::npos) << refused;

    // Put the real chain back: the next manual reload succeeds, without a restart anywhere.
    ASSERT_TRUE(write_file(files_.certificate(), kCertificate));
    const std::string restored = post("/admin/tls/reload");
    EXPECT_NE(restored.find("200 OK"), std::string::npos) << restored;
    EXPECT_NE(restored.find("\"reloaded\":true"), std::string::npos) << restored;

    // The scrape tells the same story the handler did: two successes and one failure, all three
    // labelled as having come from the route rather than from a timer.
    const std::string metrics = get("/metrics");
    EXPECT_NE(metrics.find("tinyrpc_tls_reload_total{result=\"ok\",trigger=\"admin\"} 2"),
              std::string::npos)
        << metrics;
    EXPECT_NE(metrics.find("tinyrpc_tls_reload_total{result=\"failed\",trigger=\"admin\"} 1"),
              std::string::npos)
        << metrics;
}

// A plaintext plane has nothing to re-read, and answering "reloaded" would claim a file this
// process never opened. It gets a reactor of its own instead of the fixture's: a server that
// registers with one already running on another thread cannot be a stack local, because the loop
// reaches it after the frame that built it is gone.
TEST(AdminTlsReloadPlaintextTest, SaysSoWhenThePlaneHasNoMaterial) {
    DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    Registry registry;
    AdminServerOptions options;
    options.auth_token = "s3cret";
    AdminServer plain(reactor, registry, options);
    ASSERT_TRUE(plain.start("127.0.0.1", 0).has_value());
    std::thread loop([&reactor] { (void)reactor.run(); });

    const std::string response =
        http_exchange(plain.port(),
                      "POST /admin/tls/reload HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n"
                      "Content-Length: 0\r\n\r\n");
    ASSERT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("\"reloaded\":false"), std::string::npos) << response;
    EXPECT_NE(response.find("\"tls\":false"), std::string::npos) << response;

    // Counted as an ask that had nothing to do, not as a failure: a plaintext plane answering
    // "off" is the truth, and a failure counter that moves here would page someone for nothing.
    const std::string metrics = http_exchange(
        plain.port(), "GET /metrics HTTP/1.0\r\nAuthorization: Bearer s3cret\r\n\r\n");
    EXPECT_NE(metrics.find("tinyrpc_tls_reload_total{result=\"off\",trigger=\"admin\"} 1"),
              std::string::npos)
        << metrics;

    reactor.stop();
    loop.join();
    plain.stop();
}

TEST_F(AdminTlsReloadTest, NeedsTheToken) {
    const std::string response = post("/admin/tls/reload", "");
    EXPECT_NE(response.find("401"), std::string::npos) << response;
    EXPECT_EQ(response.find("\"reloaded\""), std::string::npos) << response;
}

TEST_F(AdminTlsReloadTest, LeavesALineThatSaysWhatItDid) {
    std::mutex mutex;
    std::vector<Record> records;
    admin_->set_audit_sink([&mutex, &records](const Record& record) {
        std::lock_guard<std::mutex> lock(mutex);
        records.push_back(record);
    });

    ASSERT_NE(post("/admin/tls/reload").find("200 OK"), std::string::npos);
    ASSERT_TRUE(write_file(files_.certificate(), "not a certificate at all\n"));
    ASSERT_NE(post("/admin/tls/reload").find("500"), std::string::npos);

    std::lock_guard<std::mutex> lock(mutex);
    ASSERT_EQ(records.size(), 2u);
    EXPECT_EQ(records[0].method, "POST /admin/tls/reload");
    EXPECT_EQ(records[0].scope, "admin.tls");
    EXPECT_EQ(records[0].outcome, ErrorCode::OK);
    EXPECT_NE(records[0].detail.find("provider=" + provider_), std::string::npos)
        << records[0].detail;
    // The failed attempt is audited too: the operator who asked is the one who needs to find out
    // that the chain they just deployed does not load.
    EXPECT_NE(records[1].outcome, ErrorCode::OK);
}

}  // namespace
