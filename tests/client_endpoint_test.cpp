// ClientEndpoint: the loop plus the one connection the synchronous clients share. These cases run
// it the way an owner does -- open() from a caller thread, everything afterwards on the loop --
// and pin the second write door, the one added for an owner whose unit of work has a record
// behind it: bytes handed to write() reach the peer, a write past the connection's backlog comes
// back as the backlog's own refusal instead of being queued behind bytes the peer is not taking,
// and a write with no connection behind it says so rather than writing into nothing.

#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/internal/client_endpoint.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/resolve.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using namespace tinyrpc;
using tinyrpc::net::internal::ClientEndpoint;
using tinyrpc::net::internal::EndpointOwner;

constexpr auto kWindow = std::chrono::seconds(10);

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

// The peer a case talks to, and the case's own side of the conversation with it: what the peer
// does with the bytes is the case's business, and stopping it is this object's.
class Peer {
public:
    Peer() = default;

    Peer(const Peer&) = delete;
    Peer& operator=(const Peer&) = delete;

    ~Peer() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    // Listens on a port the kernel picks, so cases can share a machine. 0 means the case cannot
    // run: there is nothing to connect to.
    std::uint16_t listen() {
        const std::uint16_t port = listen_loopback(listener_);
        return port;
    }

    // Gives the port back without ever accepting: what a case needs to see a refused dial, which
    // is how an endpoint ends an attempt without a peer behind it.
    void close_listener() { listener_.reset(); }

    // Accepts the one peer the case expects, then runs the case's side on this thread until the
    // case stops it. Waits go through wait_socket_ready, so a listener left non-blocking does not
    // change the shape of the conversation.
    void serve(std::function<void(NativeSocket accepted)> conversation) {
        thread_ = std::thread([this, conversation = std::move(conversation)]() {
            Expected<FdGuard> accepted = accept_when_ready(listener_.get(), &stop_);
            if (!accepted.has_value()) {
                return;
            }
            conversation(accepted->get());
        });
    }

    // What the peer read, for a case that waits for bytes to arrive on the other side.
    void note(const std::uint8_t* bytes, std::size_t size) {
        std::lock_guard<std::mutex> lock(mutex_);
        received_.append(reinterpret_cast<const char*>(bytes), size);
    }

    bool saw(std::string_view text) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return received_.find(text) != std::string::npos;
    }

    const std::atomic<bool>& stop() const { return stop_; }

private:
    std::atomic<bool> stop_{false};
    FdGuard listener_;
    std::thread thread_;
    mutable std::mutex mutex_;
    std::string received_;
};

// Records what the endpoint reports and lets a case run its own code on the loop's thread, which
// is where the write door belongs.
struct Probe final : EndpointOwner {
    std::mutex mutex;
    std::condition_variable cv;
    bool ready = false;
    bool closed = false;
    ErrorCode reason = ErrorCode::OK;
    std::function<void(ClientEndpoint&)> when_ready;

    bool wait_until(std::function<bool()> predicate) {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, kWindow, std::move(predicate));
    }

    void on_endpoint_ready(ClientEndpoint& endpoint) override {
        std::function<void(ClientEndpoint&)> hook;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ready = true;
            hook = when_ready;
        }
        cv.notify_all();
        if (hook != nullptr) {
            hook(endpoint);
        }
    }

    void on_endpoint_readable(ClientEndpoint& endpoint) override {
        // Nothing in these cases sends towards the client; draining keeps a readable event from
        // being reported forever, which is what an owner that ignores it would cause.
        std::uint8_t chunk[4096];
        for (;;) {
            const IoResult got = endpoint.read(MutableBufferView(chunk, sizeof(chunk)));
            if (got.ok() && got.bytes > 0) {
                continue;
            }
            if (got.interrupted()) {
                continue;
            }
            return;
        }
    }

    void on_endpoint_tick(ClientEndpoint& endpoint, std::uint64_t now_ms) override {
        (void)endpoint;
        (void)now_ms;
    }

    void on_endpoint_closed(ClientEndpoint& endpoint, ErrorCode why) override {
        (void)endpoint;
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            reason = why;
        }
        cv.notify_all();
    }
};

// Polls a flag a loop task raises, bounded by the same window every wait here uses. A task posted
// by run() returns before it ran, so waiting for it is the caller's job.
bool wait_flag(const std::atomic<bool>& flag) {
    const auto deadline = std::chrono::steady_clock::now() + kWindow;
    while (!flag.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

}  // namespace

TEST(ClientEndpointTest, BytesWrittenOnTheLoopReachThePeer) {
    Peer peer;
    const std::uint16_t port = peer.listen();
    ASSERT_NE(port, 0);
    peer.serve([&peer](NativeSocket accepted) {
        std::uint8_t buffer[512];
        while (!peer.stop().load()) {
            if (wait_socket_ready(accepted, true, false, 50) <= 0) {
                continue;
            }
            const std::ptrdiff_t got = recv_socket(accepted, buffer, sizeof(buffer));
            if (got == 0) {
                return;
            }
            if (got < 0) {
                continue;
            }
            peer.note(buffer, static_cast<std::size_t>(got));
        }
    });

    Resolver resolver;
    Probe probe;
    bool wrote = false;
    Expected<void> written;
    probe.when_ready = [&probe, &wrote, &written](ClientEndpoint& endpoint) {
        const Expected<void> result = endpoint.write(BufferView(std::string_view("hello")));
        {
            std::lock_guard<std::mutex> lock(probe.mutex);
            written = result;
            wrote = true;
        }
        probe.cv.notify_all();
    };

    ClientEndpoint endpoint(probe, resolver, "127.0.0.1", port);
    ASSERT_TRUE(endpoint.open(tls::Assembly{}, tls::Custom{}, 5000).has_value());
    // ready and the hook are two steps on the loop -- the endpoint publishes the state, then hands
    // the owner its turn -- so waiting for the state alone would race the write.
    ASSERT_TRUE(probe.wait_until([&probe, &wrote] { return probe.ready && wrote; }));
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        ASSERT_TRUE(wrote);
        EXPECT_TRUE(written.has_value());
    }

    const auto deadline = std::chrono::steady_clock::now() + kWindow;
    while (!peer.saw("hello")) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the peer never saw the write";
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    endpoint.close();
}

TEST(ClientEndpointTest, AWritePastTheBacklogComesBackAsTheBacklogsOwnRefusal) {
    Peer peer;
    const std::uint16_t port = peer.listen();
    ASSERT_NE(port, 0);
    // A peer that accepts and then says nothing: the socket keeps its receive buffer and stops
    // taking bytes, which is the state a write has to be measured against.
    peer.serve([&peer](NativeSocket accepted) {
        (void)accepted;
        while (!peer.stop().load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });

    Resolver resolver;
    Probe probe;
    bool wrote = false;
    Expected<void> written;
    // Larger than the connection's bound in one piece, so the answer does not depend on how much
    // of an earlier write the socket happened to take.
    const std::string oversized(CONNECTION_MAX_WRITE_BACKLOG_SIZE + 1, 'x');
    probe.when_ready = [&probe, &wrote, &written, &oversized](ClientEndpoint& endpoint) {
        const Expected<void> result = endpoint.write(BufferView(oversized));
        {
            std::lock_guard<std::mutex> lock(probe.mutex);
            written = result;
            wrote = true;
        }
        probe.cv.notify_all();
    };

    ClientEndpoint endpoint(probe, resolver, "127.0.0.1", port);
    ASSERT_TRUE(endpoint.open(tls::Assembly{}, tls::Custom{}, 5000).has_value());
    ASSERT_TRUE(probe.wait_until([&probe, &wrote] { return probe.ready && wrote; }));
    {
        std::lock_guard<std::mutex> lock(probe.mutex);
        ASSERT_TRUE(wrote);
        ASSERT_FALSE(written.has_value());
        EXPECT_EQ(written.error(), ErrorCode::RESOURCE_EXHAUSTED);
    }
    endpoint.close();
}

TEST(ClientEndpointTest, AWriteWithNoConnectionBehindItSaysSo) {
    Peer peer;
    const std::uint16_t port = peer.listen();
    ASSERT_NE(port, 0);
    // Nothing listens here any more, so the attempt ends on a refused dial: the endpoint retires
    // the connection it never got, and what is left is an owner holding an endpoint with nothing
    // behind it -- exactly what a later write has to answer for.
    peer.close_listener();

    Resolver resolver;
    Probe probe;
    ClientEndpoint endpoint(probe, resolver, "127.0.0.1", port);
    ASSERT_TRUE(endpoint.open(tls::Assembly{}, tls::Custom{}, 5000).has_value());
    ASSERT_TRUE(probe.wait_until([&probe] { return probe.closed; }));
    ASSERT_FALSE(endpoint.connected());

    std::atomic<bool> ran{false};
    Expected<void> written;
    ASSERT_TRUE(endpoint
                    .run([&endpoint, &written, &ran]() {
                        written = endpoint.write(BufferView(std::string_view("x")));
                        ran.store(true);
                    })
                    .has_value());
    ASSERT_TRUE(wait_flag(ran));
    ASSERT_FALSE(written.has_value());
    EXPECT_EQ(written.error(), ErrorCode::CONNECTION_CLOSED);
    endpoint.close();
}
