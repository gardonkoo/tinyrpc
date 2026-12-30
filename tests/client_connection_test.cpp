// ClientConnection: the event-loop client connection driver. These cases run it the way its
// owner will -- started from the loop's thread, driven by the loop, expired by the owner's tick --
// and check what the handler sees at each end: bytes moving, a refusal, a deadline, a side that
// went quiet, and a record layer negotiated without a blocking call on the loop.

#include "gtest/gtest.h"

#include "tls_fixture.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/async_dial.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/client_connection.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/assembly.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/registry.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_options.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using namespace tinyrpc;
using tinyrpc::net::internal::ClientConnection;
using tinyrpc::net::internal::ClientDriver;
using tinyrpc::net::internal::IoDriverHolder;

constexpr auto kWindow = std::chrono::seconds(10);

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

std::uint16_t listen_loopback(FdGuard& listener_out) {
    auto listener = create_tcp_listener("127.0.0.1", 0);
    EXPECT_TRUE(listener.has_value());
    if (!listener.has_value()) {
        return 0;
    }
    const auto port = bound_port(listener->get());
    EXPECT_TRUE(port.has_value());
    listener_out = std::move(*listener);
    return port.value_or(0);
}

std::uint16_t closed_loopback_port() {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    listener.reset();
    return port;
}

std::string_view first_provider() {
    const std::vector<std::string_view> providers = tinyrpc::tls::available_providers();
    return providers.empty() ? std::string_view{} : providers.front();
}

tinyrpc::tls::Assembly server_assembly(const tinyrpc::test::CertificateFiles& files,
                                       std::string_view provider) {
    const auto assembly =
        tinyrpc::tls::make_assembly(tinyrpc::test::server_settings(provider, files));
    return assembly.has_value() ? assembly.value() : tinyrpc::tls::Assembly{};
}

tinyrpc::tls::Assembly client_assembly(const tinyrpc::test::CertificateFiles& files,
                                       std::string_view provider) {
    const auto assembly =
        tinyrpc::tls::make_assembly(tinyrpc::test::client_settings(provider, files));
    return assembly.has_value() ? assembly.value() : tinyrpc::tls::Assembly{};
}

// A client configuration that names no peer and verifies nothing: for cases whose peer is not a
// real TLS endpoint at all, where only the path into the handshake matters.
tinyrpc::tls::Assembly unnamed_client_assembly(std::string_view provider) {
    tinyrpc::tls::TlsSettings settings;
    settings.enabled = true;
    settings.provider = std::string(provider);
    settings.options.role = tinyrpc::tls::Role::Client;
    settings.options.verify_peer = false;
    settings.options.verify_hostname = false;
    const auto assembly = tinyrpc::tls::make_assembly(settings);
    return assembly.has_value() ? assembly.value() : tinyrpc::tls::Assembly{};
}

// Records what the connection reports so a case can wait for it. Everything a callback touches
// sits under one mutex; hooks run after the lock is dropped so they may call into the connection.
struct Probe final : ClientConnection::Handler {
    std::mutex mutex;
    std::condition_variable cv;
    bool connected = false;
    bool writable = false;
    // What the queue still held at the moment the writable signal arrived. The signal is defined
    // as "the held backlog drained", so a case can report a non-zero value instead of guessing.
    std::size_t queued_at_writable = 0;
    bool closed = false;
    ErrorCode reason = ErrorCode::OK;
    std::string received;
    std::function<void(ClientConnection&)> when_connected;
    std::function<void(ClientConnection&)> when_readable;
    std::function<void(ClientConnection&)> when_closed;

    void on_connected(std::function<void(ClientConnection&)> hook) {
        std::lock_guard<std::mutex> lock(mutex);
        when_connected = std::move(hook);
    }

    void on_readable(std::function<void(ClientConnection&)> hook) {
        std::lock_guard<std::mutex> lock(mutex);
        when_readable = std::move(hook);
    }

    void on_closed(std::function<void(ClientConnection&)> hook) {
        std::lock_guard<std::mutex> lock(mutex);
        when_closed = std::move(hook);
    }

    bool has_closed() {
        std::lock_guard<std::mutex> lock(mutex);
        return closed;
    }

    ErrorCode closed_reason() {
        std::lock_guard<std::mutex> lock(mutex);
        return reason;
    }

    void on_client_connected(ClientConnection& connection) override {
        std::function<void(ClientConnection&)> hook;
        {
            std::lock_guard<std::mutex> lock(mutex);
            connected = true;
            hook = when_connected;
        }
        cv.notify_all();
        if (hook) {
            hook(connection);
        }
    }

    void on_client_readable(ClientConnection& connection) override {
        std::function<void(ClientConnection&)> hook;
        {
            std::lock_guard<std::mutex> lock(mutex);
            hook = when_readable;
        }
        if (hook) {
            hook(connection);
            return;
        }
        drain(connection);
    }

    void on_client_writable(ClientConnection& connection) override {
        {
            std::lock_guard<std::mutex> lock(mutex);
            writable = true;
            queued_at_writable = connection.pending_write();
        }
        cv.notify_all();
    }

    void on_client_closed(ClientConnection& connection, ErrorCode why) override {
        std::function<void(ClientConnection&)> hook;
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            reason = why;
            hook = when_closed;
        }
        cv.notify_all();
        if (hook) {
            hook(connection);
        }
    }

    void drain(ClientConnection& connection) {
        std::uint8_t chunk[512];
        for (;;) {
            const IoResult got = connection.read(MutableBufferView(chunk, sizeof(chunk)));
            if (got.ok() && got.bytes > 0) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    received.append(reinterpret_cast<const char*>(chunk),
                                    static_cast<std::size_t>(got.bytes));
                }
                cv.notify_all();
                continue;
            }
            if (got.peer_closed()) {
                connection.close();
                return;
            }
            if (got.interrupted()) {
                continue;
            }
            return;
        }
    }
};

template <typename Predicate>
bool wait_until(Probe& probe, Predicate ready) {
    std::unique_lock<std::mutex> lock(probe.mutex);
    return probe.cv.wait_for(lock, kWindow, [&] { return ready(); });
}

std::string received_text(Probe& probe) {
    std::lock_guard<std::mutex> lock(probe.mutex);
    return probe.received;
}

// Accepts the one peer the case expects. The listener is non-blocking, so an accept before the
// client arrives would fail with EAGAIN and drop the listener; wait for the connection instead.
Expected<FdGuard> accept_when_ready(NativeSocket listener_fd, const std::atomic<bool>* stop) {
    while (!stop->load()) {
        if (wait_socket_ready(listener_fd, true, false, 50) > 0) {
            return accept_socket(listener_fd);
        }
    }
    return ErrorCode::CONNECTION_CLOSED;
}

// A plain TCP echo server: accepts one peer, echoes whatever arrives, and leaves when the peer
// closes or the case raises the stop flag.
std::thread plain_echo_server(FdGuard listener, const std::atomic<bool>* stop) {
    return std::thread([listener = std::move(listener), stop]() {
        Expected<FdGuard> accepted = accept_when_ready(listener.get(), stop);
        if (!accepted.has_value()) {
            return;
        }
        std::uint8_t buffer[512];
        while (!stop->load()) {
            if (wait_socket_ready(accepted->get(), true, false, 50) <= 0) {
                continue;
            }
            const std::ptrdiff_t got = recv_socket(accepted->get(), buffer, sizeof(buffer));
            if (got == 0) {
                return;
            }
            if (got < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            std::size_t sent = 0;
            while (sent < static_cast<std::size_t>(got) && !stop->load()) {
                const std::ptrdiff_t wrote = send_socket(accepted->get(), buffer + sent,
                                                         static_cast<std::size_t>(got) - sent);
                if (wrote > 0) {
                    sent += static_cast<std::size_t>(wrote);
                    continue;
                }
                (void)wait_socket_ready(accepted->get(), false, true, 50);
            }
        }
    });
}

// A peer that accepts and then says nothing at all: what a record layer waiting for a first
// flight that never comes looks like, and what a stalled handshake test needs.
std::thread silent_server(FdGuard listener, const std::atomic<bool>* stop) {
    return std::thread([listener = std::move(listener), stop]() {
        Expected<FdGuard> accepted = accept_when_ready(listener.get(), stop);
        if (!accepted.has_value()) {
            return;
        }
        while (!stop->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
}

// A peer that answers with something that is not a TLS record.
std::thread garbage_server(FdGuard listener, const std::atomic<bool>* stop) {
    return std::thread([listener = std::move(listener), stop]() {
        Expected<FdGuard> accepted = accept_when_ready(listener.get(), stop);
        if (!accepted.has_value()) {
            return;
        }
        const char junk[] = "HTTP/1.1 400 Bad Request\r\n\r\n";
        (void)send_socket(accepted->get(), reinterpret_cast<const std::uint8_t*>(junk),
                          sizeof(junk) - 1);
        while (!stop->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
}

// A server-side record layer driven from this thread: advances its own handshake through the same
// Transport seam, then echoes plaintext back. The accepted socket may be blocking or not; every
// step either makes progress or waits for readiness first.
std::thread tls_echo_server(FdGuard listener, tinyrpc::tls::Assembly server,
                            const std::atomic<bool>* stop) {
    return std::thread([listener = std::move(listener), server = std::move(server), stop]() {
        Expected<FdGuard> accepted = accept_when_ready(listener.get(), stop);
        if (!accepted.has_value()) {
            return;
        }
        const std::shared_ptr<const tinyrpc::tls::Factory> factory = server.factory();
        if (factory == nullptr) {
            return;
        }
        std::unique_ptr<Transport> stream = (*factory)(std::move(*accepted));
        if (stream == nullptr) {
            return;
        }
        std::uint8_t buffer[1024];
        while (!stop->load()) {
            (void)stream->write(BufferView{});
            if (stream->plaintext_ready()) {
                break;
            }
            const std::optional<IoStatus> status = stream->last_status();
            if (status == IoStatus::FAILED || status == IoStatus::PEER_CLOSED) {
                return;
            }
            (void)wait_socket_ready(stream->fd(), true, true, 50);
        }
        if (!stream->plaintext_ready()) {
            return;
        }
        while (!stop->load()) {
            const std::ptrdiff_t got = stream->read(MutableBufferView(buffer, sizeof(buffer)));
            if (got > 0) {
                std::size_t offset = 0;
                while (offset < static_cast<std::size_t>(got) && !stop->load()) {
                    const std::ptrdiff_t sent = stream->write(
                        BufferView(buffer + offset, static_cast<std::size_t>(got) - offset));
                    if (sent > 0) {
                        offset += static_cast<std::size_t>(sent);
                        continue;
                    }
                    const std::optional<IoStatus> status = stream->last_status();
                    if (status == IoStatus::FAILED || status == IoStatus::PEER_CLOSED) {
                        return;
                    }
                    if (stream->pending_output() != 0) {
                        (void)stream->write(BufferView{});
                    }
                    (void)wait_socket_ready(stream->fd(), true, true, 50);
                }
                continue;
            }
            const std::optional<IoStatus> status = stream->last_status();
            if (got == 0 || status == IoStatus::FAILED || status == IoStatus::PEER_CLOSED) {
                return;
            }
            (void)wait_socket_ready(stream->fd(), true, true, 50);
        }
    });
}

class ClientConnectionTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        holder_ = std::make_unique<IoDriverHolder>(reactor_);
        loop_ = std::thread([this] { (void)reactor_.run(); });
        // The id is taken from inside the loop: std::thread::get_id() can still be the
        // default id while the new thread has not begun to run, and comparing against that
        // would call a loop-side callback off-loop on a loaded machine.
        loop_thread_ = on_loop([] { return std::this_thread::get_id(); });
        driver_ = on_loop([this] {
            return std::make_unique<ClientDriver>(
                holder_->get(), resolver_,
                [this](std::string_view host, std::uint16_t port) -> Expected<EndpointSet> {
                    std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)> hook;
                    {
                        std::lock_guard<std::mutex> lock(lookup_mutex_);
                        hook = lookup_;
                    }
                    if (hook) {
                        return hook(host, port);
                    }
                    return resolver_.resolve(host, port);
                });
        });
        conn_ = on_loop([this] { return std::make_unique<ClientConnection>(*driver_, probe_); });
    }

    void TearDown() override {
        release_on_loop([this] { conn_.reset(); });
        stop_.store(true);
        for (std::thread& server : servers_) {
            if (server.joinable()) {
                server.join();
            }
        }
        release_on_loop([this] { driver_.reset(); });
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

    template <typename Task>
    void release_on_loop(Task task) {
        std::atomic<bool> done{false};
        reactor_.post([&task, &done]() {
            task();
            done = true;
        });
        while (!done) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void set_lookup(std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)> lookup) {
        std::lock_guard<std::mutex> lock(lookup_mutex_);
        lookup_ = std::move(lookup);
    }

    // Every name the cases dial resolves to the loopback address the peer listens on: the point of
    // the lookup hook is to keep DNS out of the test, not to exercise it.
    void loopback_lookup() {
        set_lookup([](std::string_view host, std::uint16_t port) -> Expected<EndpointSet> {
            if (host == "127.0.0.1" || host == "localhost" || host == "service.test") {
                return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", port}};
            }
            return ErrorCode::NOT_FOUND;
        });
    }

    ClientConnection::Target target(std::string host, std::uint16_t port) {
        ClientConnection::Target value;
        value.host = std::move(host);
        value.port = port;
        return value;
    }

    Expected<void> start(ClientConnection::Target value,
                         std::uint64_t deadline_ms = now_ms() + 8000) {
        return on_loop([this, value = std::move(value), deadline_ms]() mutable {
            return conn_->start(std::move(value), deadline_ms);
        });
    }

    ClientConnection::State state() {
        return on_loop([this] { return conn_->state(); });
    }

    std::string await_received(Probe& probe, std::size_t size) {
        (void)wait_until(probe, [&] { return probe.received.size() >= size; });
        return received_text(probe);
    }

    Probe probe_;
    std::atomic<bool> stop_{false};
    std::vector<std::thread> servers_;

protected:
    tinyrpc::DefaultReactor reactor_;
    tinyrpc::Resolver resolver_;
    std::mutex lookup_mutex_;
    std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)> lookup_;
    std::unique_ptr<IoDriverHolder> holder_;
    std::thread loop_;
    std::thread::id loop_thread_;
    std::unique_ptr<ClientDriver> driver_;
    std::unique_ptr<ClientConnection> conn_;
};

TEST_F(ClientConnectionTest, ConnectsToALiteralAddressAndCarriesBytes) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(plain_echo_server(std::move(listener), &stop_));
    loopback_lookup();

    std::atomic<bool> connected_on_loop{false};
    probe_.on_connected([&](ClientConnection& connection) {
        connected_on_loop = std::this_thread::get_id() == loop_thread_;
        (void)connection.write(BufferView("ping"));
    });

    ASSERT_TRUE(start(target("127.0.0.1", port)).has_value());
    // Wait for the hook's own verdict, not for the probe's "connected" flag: the probe records the
    // connection before it calls the hook, so reading the flag in between races with the callback
    // it is supposed to describe.
    ASSERT_TRUE(wait_until(probe_, [&] { return connected_on_loop.load(); }))
        << "never connected on the loop";
    EXPECT_EQ(await_received(probe_, 4), "ping");
    EXPECT_EQ(on_loop([this] { return conn_->close_reason(); }), ErrorCode::OK);
}

// The name is resolved on a worker thread, never on the loop that started the connect.
TEST_F(ClientConnectionTest, ResolvesANameOffTheLoopBeforeDialing) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(plain_echo_server(std::move(listener), &stop_));

    std::atomic<bool> resolved_on_loop_thread{true};
    std::atomic<bool> asked{false};
    std::string asked_host;
    std::uint16_t asked_port = 0;
    std::mutex asked_mutex;
    set_lookup([&](std::string_view host, std::uint16_t where) -> Expected<EndpointSet> {
        resolved_on_loop_thread =
            resolved_on_loop_thread.load() && std::this_thread::get_id() == loop_thread_;
        {
            std::lock_guard<std::mutex> lock(asked_mutex);
            asked_host.assign(host);
            asked_port = where;
        }
        asked = true;
        return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", where}};
    });

    ASSERT_TRUE(start(target("service.test", port)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.connected; })) << "never connected";
    EXPECT_TRUE(asked.load());
    EXPECT_FALSE(resolved_on_loop_thread.load()) << "the lookup ran on the loop thread";
    {
        std::lock_guard<std::mutex> lock(asked_mutex);
        EXPECT_EQ(asked_host, "service.test");
        EXPECT_EQ(asked_port, port);
    }
}

// A refused address is reported, not waited out, and the platform's own number travels with it.
TEST_F(ClientConnectionTest, ReportsARefusedAddressWithoutWaiting) {
    const std::uint16_t port = closed_loopback_port();
    ASSERT_NE(port, 0);
    loopback_lookup();

    ASSERT_TRUE(start(target("127.0.0.1", port)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed; }));
    EXPECT_EQ(probe_.closed_reason(), ErrorCode::SOCKET_IO_ERROR);
#if !defined(TINYRPC_IO_IOCP)
    EXPECT_NE(on_loop([this] { return conn_->socket_error(); }), 0);
#endif
}

TEST_F(ClientConnectionTest, RefusesABadTargetAndASecondStart) {
    EXPECT_EQ(start(target("127.0.0.1", 0)).error(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(start(target("", 1234)).error(), ErrorCode::INVALID_ARGUMENT);

    std::promise<void> gate;
    std::shared_future<void> keep = gate.get_future().share();
    std::atomic<bool> entered{false};
    set_lookup([keep, &entered](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
        entered = true;
        keep.wait();
        return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", port}};
    });
    ASSERT_TRUE(start(target("service.test", 1234)).has_value());
    while (!entered) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(
        on_loop([this] { return conn_->start(target("service.test", 1234), now_ms()); }).error(),
        ErrorCode::INVALID_ARGUMENT);
    release_on_loop([this] { conn_->close(); });
    gate.set_value();
}

// A resolution that never answers ends at the owner's tick, not before it and not after.
TEST_F(ClientConnectionTest, ExpiresAStalledResolutionAtItsDeadline) {
    std::promise<void> gate;
    std::shared_future<void> keep = gate.get_future().share();
    std::atomic<bool> entered{false};
    set_lookup([keep, &entered](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
        entered = true;
        keep.wait();
        return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", port}};
    });

    ASSERT_TRUE(start(target("service.test", 1234), now_ms() + 10).has_value());
    while (!entered) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // The tick just before the deadline ends nothing; the tick at the deadline ends it. The
    // deadline is read back from the connection rather than derived from a clock reading here, so
    // the check does not depend on how long the worker took to enter the lookup.
    const std::uint64_t deadline = on_loop([this] { return conn_->deadline_ms(); });
    EXPECT_FALSE(on_loop([this, deadline] { return conn_->expire(deadline - 1); }));
    EXPECT_TRUE(on_loop([this, deadline] { return conn_->expire(deadline); }));
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed; }));
    EXPECT_EQ(probe_.closed_reason(), ErrorCode::CONNECTION_TIMEOUT);
    EXPECT_EQ(on_loop([this] { return driver_->lookup().pending(); }), 0U);
    gate.set_value();
}

// Closing a connection still resolving drops its lookup without calling the handler back.
TEST_F(ClientConnectionTest, CloseWhileResolvingCancelsTheLookup) {
    std::promise<void> gate;
    std::shared_future<void> keep = gate.get_future().share();
    std::atomic<bool> entered{false};
    set_lookup([keep, &entered](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
        entered = true;
        keep.wait();
        return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", port}};
    });

    ASSERT_TRUE(start(target("service.test", 1234)).has_value());
    while (!entered) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    release_on_loop([this] { conn_->close(); });
    EXPECT_EQ(on_loop([this] { return driver_->lookup().pending(); }), 0U);
    EXPECT_EQ(state(), ClientConnection::State::Closed);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(probe_.has_closed());
    gate.set_value();
}

// Closing a connection still dialing cancels the dial: nothing is left pending and nothing calls
// back on a closed connection.
TEST_F(ClientConnectionTest, CloseWhileDialingCancelsTheDial) {
    // An address that does not answer: the dial stays in flight until it is cancelled.
    set_lookup([](std::string_view, std::uint16_t port) -> Expected<EndpointSet> {
        return EndpointSet{tinyrpc::Endpoint{"10.255.255.1", port}};
    });
    ASSERT_TRUE(start(target("blackhole.test", 9)).has_value());

    for (int attempt = 0; attempt < 2000 && state() != ClientConnection::State::Dialing;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(state(), ClientConnection::State::Dialing);
    release_on_loop([this] { conn_->close(); });
    EXPECT_EQ(on_loop([this] { return driver_->dialer().pending(); }), 0U);
    EXPECT_EQ(state(), ClientConnection::State::Closed);

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(probe_.has_closed());
}

// A record layer is negotiated on the loop: the peer name is resolved off it, the association is
// decided from the answers, and no step blocks the thread that drives the connect.
TEST_F(ClientConnectionTest, TlsConnectsToALoopbackEchoServerAndCarriesBytes) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());
    const tinyrpc::tls::Assembly server = server_assembly(files, provider);
    ASSERT_TRUE(server.enabled()) << "the [tls] section did not resolve";
    const tinyrpc::tls::Assembly client = client_assembly(files, provider);
    ASSERT_TRUE(client.enabled()) << "the [tls] section did not resolve";

    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(tls_echo_server(std::move(listener), server, &stop_));
    loopback_lookup();

    probe_.on_connected(
        [](ClientConnection& connection) { (void)connection.write(BufferView("tls-ping")); });

    ClientConnection::Target value = target("127.0.0.1", port);
    value.tls = client;
    ASSERT_TRUE(start(std::move(value)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed || probe_.received.size() >= 8; }))
        << "nothing came back from the TLS peer, state " << static_cast<int>(state()) << ", "
        << "reason " << static_cast<int>(on_loop([this] { return conn_->close_reason(); }));
    EXPECT_FALSE(probe_.has_closed());
    EXPECT_EQ(await_received(probe_, 8), "tls-ping");
}

// The association check fails closed: an address that does not belong to the configured peer
// name is refused before any dial is started.
TEST_F(ClientConnectionTest, RefusesADialWhoseAddressesDoNotBelongToTheConfiguredName) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    tinyrpc::test::CertificateFiles files;
    ASSERT_TRUE(files.ok());
    const tinyrpc::tls::Assembly client = client_assembly(files, provider);
    ASSERT_TRUE(client.enabled()) << "the [tls] section did not resolve";

    // 127.0.0.1 is what is dialed; the configuration is built for `localhost`, which the answers
    // say lives at 127.0.0.2 instead -- no common address, so no dial.
    set_lookup([](std::string_view host, std::uint16_t port) -> Expected<EndpointSet> {
        if (host == "127.0.0.1") {
            return EndpointSet{tinyrpc::Endpoint{"127.0.0.1", port}};
        }
        if (host == "localhost") {
            return EndpointSet{tinyrpc::Endpoint{"127.0.0.2", port}};
        }
        return ErrorCode::NOT_FOUND;
    });

    ClientConnection::Target value = target("127.0.0.1", 4321);
    value.tls = client;
    ASSERT_TRUE(start(std::move(value)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed; }));
    EXPECT_EQ(probe_.closed_reason(), ErrorCode::INVALID_ARGUMENT);
    EXPECT_EQ(on_loop([this] { return driver_->dialer().pending(); }), 0U);
}

// A handshake that cannot succeed is a verdict, not a wait: the peer that is not a TLS endpoint
// ends as a broken connection instead of holding the connect until its deadline.
TEST_F(ClientConnectionTest, TlsHandshakeFailureEndsTheConnectAsABrokenConnection) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    const tinyrpc::tls::Assembly client = unnamed_client_assembly(provider);
    ASSERT_TRUE(client.enabled()) << "the [tls] section did not resolve";

    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(garbage_server(std::move(listener), &stop_));
    loopback_lookup();

    ClientConnection::Target value = target("127.0.0.1", port);
    value.tls = client;
    ASSERT_TRUE(start(std::move(value), now_ms() + 60000).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed; }))
        << "a failed handshake was left waiting for its deadline";
    EXPECT_EQ(probe_.closed_reason(), ErrorCode::SOCKET_IO_ERROR);
}

// A handshake that never finishes is ended by the owner's tick, not by the peer.
TEST_F(ClientConnectionTest, ExpiresAStalledHandshakeAtItsDeadline) {
    const std::string_view provider = first_provider();
    if (provider.empty()) {
        GTEST_SKIP() << "this build carries no TLS provider";
    }
    const tinyrpc::tls::Assembly client = unnamed_client_assembly(provider);
    ASSERT_TRUE(client.enabled()) << "the [tls] section did not resolve";

    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(silent_server(std::move(listener), &stop_));
    loopback_lookup();

    ClientConnection::Target value = target("127.0.0.1", port);
    value.tls = client;
    ASSERT_TRUE(start(std::move(value), now_ms() + 10).has_value());
    for (int attempt = 0; attempt < 2000 && state() != ClientConnection::State::Handshaking;
         ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(state(), ClientConnection::State::Handshaking);

    EXPECT_TRUE(on_loop([this] { return conn_->expire(now_ms() + 60000); }));
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.closed; }));
    EXPECT_EQ(probe_.closed_reason(), ErrorCode::CONNECTION_TIMEOUT);
}

// The backlog is bounded, refuses what would exceed it, and reports when a held backlog drains.
TEST_F(ClientConnectionTest, WriteBacklogIsBoundedAndDrainsWithAWritableSignal) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);

    // The peer accepts but does not read until told: that is what fills the socket and makes the
    // connection hold a backlog.
    std::promise<void> release_reads;
    std::shared_future<void> keep = release_reads.get_future().share();
    const std::atomic<bool>* stop = &stop_;
    servers_.emplace_back([listener = std::move(listener), keep, stop]() {
        Expected<FdGuard> accepted = accept_when_ready(listener.get(), stop);
        if (!accepted.has_value()) {
            return;
        }
        keep.wait();
        std::uint8_t buffer[4096];
        while (!stop->load()) {
            if (wait_socket_ready(accepted->get(), true, false, 50) <= 0) {
                continue;
            }
            if (recv_socket(accepted->get(), buffer, sizeof(buffer)) <= 0) {
                return;
            }
        }
    });
    loopback_lookup();

    ClientConnection::Target value = target("127.0.0.1", port);
    value.max_write_backlog = 512 * 1024;
    ASSERT_TRUE(start(std::move(value)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.connected; })) << "never connected";

    // Fill the socket until it pushes back. Whatever the kernel buffers, the bound is the
    // connection's: the chunk that would cross it is refused, and a held backlog is visible.
    const std::string chunk(64 * 1024, 'x');
    bool saw_backlog = false;
    bool refused = false;
    for (int attempt = 0; attempt < 1024 && !refused; ++attempt) {
        const Expected<void> wrote =
            on_loop([&] { return conn_->write(BufferView(chunk.data(), chunk.size())); });
        if (!wrote.has_value()) {
            EXPECT_EQ(wrote.error(), ErrorCode::RESOURCE_EXHAUSTED);
            refused = true;
            break;
        }
        saw_backlog = saw_backlog || on_loop([this] { return conn_->pending_write() != 0U; });
    }
    EXPECT_TRUE(saw_backlog) << "the socket never pushed back; nothing was held";
    EXPECT_TRUE(refused) << "the backlog bound never refused a chunk";

    // A writable signal can arrive while the socket is still being filled: the peer's kernel
    // acknowledges bytes it has not handed to its application yet, which frees the send buffer and
    // drains the held backlog for a moment before the next chunk refills it. What this case is
    // about is the signal that follows the release, so the record starts clean here.
    {
        std::lock_guard<std::mutex> lock(probe_.mutex);
        probe_.writable = false;
        probe_.queued_at_writable = 0;
    }
    release_reads.set_value();
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.writable; }));
    EXPECT_EQ(probe_.queued_at_writable, 0U) << "the signal fired while bytes were still held";
    EXPECT_EQ(on_loop([this] { return conn_->pending_write(); }), 0U);
}

// Suspending reading hands the bytes back to TCP: nothing reaches the handler until it resumes,
// and the bytes that arrived in between are delivered once it does.
TEST_F(ClientConnectionTest, PausedReadingHoldsBytesUntilResumed) {
    FdGuard listener;
    const std::uint16_t port = listen_loopback(listener);
    ASSERT_NE(port, 0);
    servers_.push_back(plain_echo_server(std::move(listener), &stop_));
    loopback_lookup();

    probe_.on_connected([](ClientConnection& connection) {
        (void)connection.set_read_paused(true);
        (void)connection.write(BufferView("held"));
    });

    ASSERT_TRUE(start(target("127.0.0.1", port)).has_value());
    ASSERT_TRUE(wait_until(probe_, [&] { return probe_.connected; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_TRUE(received_text(probe_).empty()) << "bytes arrived while reading was paused";

    ASSERT_TRUE(on_loop([this] { return conn_->set_read_paused(false); }).has_value());
    EXPECT_EQ(await_received(probe_, 4), "held");
}

}  // namespace