#ifndef TINYRPC_TESTS_TLS_SCRIPTED_SESSION_HPP
#define TINYRPC_TESTS_TLS_SCRIPTED_SESSION_HPP

// A record layer that answers from a script, shared by every test that needs one. `Session`
// and `Context` are interfaces, so the whole adapter above the cryptography -- and the HTTP
// clients that read its answers -- can be exercised in a build that links no TLS backend at
// all, which is exactly the configuration the coverage build uses.
//
// Nothing here judges an answer: a test sets the fields it cares about and the transport or
// client under test is the only thing that interprets them.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::test {

// Counters live outside the session because the interesting ones are read after the transport
// has destroyed it: a destructor that skipped shutdown() would be invisible otherwise.
struct SessionCounters {
    int handshake_calls = 0;
    int reads = 0;
    int flushes = 0;
    int shutdowns = 0;
    int destructions = 0;
    int write_calls = 0;
    // Everything handed to the record layer, kept here rather than on the session so a test
    // can still read it after the client closed and destroyed the session.
    std::vector<std::string> writes;
};

// One flush_pending() answer: what it returns, what errno it leaves behind, and how much
// ciphertext is still owed afterwards.
struct FlushStep {
    std::ptrdiff_t result = 0;
    int error = 0;
    std::size_t owed_after = 0;
};

// A record layer that does exactly what the test tells it to. Every answer the adapter can
// see -- handshake progress, plaintext, a partial write, a broken socket -- is a field here.
class FakeSession final : public tls::Session {
public:
    explicit FakeSession(SessionCounters& counters,
                         NativeSocket descriptor = static_cast<NativeSocket>(7))
        : counters_(counters), descriptor_(descriptor) {}

    ~FakeSession() override { ++counters_.destructions; }

    NativeSocket fd() const noexcept override { return descriptor_; }

    tls::HandshakeStatus handshake() override {
        ++counters_.handshake_calls;
        return handshake_result;
    }

    std::ptrdiff_t read(MutableBufferView destination) override {
        ++counters_.reads;
        if (plaintext.empty()) {
            if (read_result < 0) {
                // What a backend leaves behind: "no plaintext yet" is EAGAIN, a dead stream is
                // the platform's own error.
                errno = read_error;
            }
            return read_result;
        }
        const std::size_t moved = std::min(plaintext.size(), destination.size());
        std::memcpy(destination.data(), plaintext.data(), moved);
        plaintext.erase(0, moved);
        return static_cast<std::ptrdiff_t>(moved);
    }

    std::ptrdiff_t write(BufferView source) override {
        ++counters_.write_calls;
        written.emplace_back(source.as_string_view());
        counters_.writes.emplace_back(source.as_string_view());
        if (write_results.empty()) {
            return static_cast<std::ptrdiff_t>(source.size());
        }
        const std::ptrdiff_t result = write_results.front();
        write_results.erase(write_results.begin());
        return result;
    }

    std::ptrdiff_t flush_pending() override {
        ++counters_.flushes;
        if (flush_script.empty()) {
            owed = 0;
            return 0;
        }
        const FlushStep step = flush_script.front();
        flush_script.erase(flush_script.begin());
        errno = step.error;
        owed = step.owed_after;
        return step.result;
    }

    std::size_t pending_output() const override { return owed; }

    std::string negotiated_alpn() const override { return alpn; }

    std::string peer_identity() const override { return identity; }

    void shutdown() noexcept override { ++counters_.shutdowns; }

    tls::HandshakeStatus handshake_result = tls::HandshakeStatus::Done;
    std::string plaintext;
    // A session with nothing to hand over says "try later", not "closed": zero is EOF at the
    // record layer (TlsTransport says so, and its own case pins it), and a scripted peer that has
    // finished its handshake and gone quiet has not hung up. A script that means a hung-up peer
    // sets this to zero, which is what the cases about a dead stream do.
    std::ptrdiff_t read_result = -1;
    int read_error = 0;
    std::size_t owed = 0;
    std::string identity = "peer.example";
    std::string alpn;
    std::vector<std::ptrdiff_t> write_results;
    std::vector<FlushStep> flush_script;
    std::vector<std::string> written;

private:
    SessionCounters& counters_;
    NativeSocket descriptor_ = static_cast<NativeSocket>(7);
};

// A configuration that hands out the scripted sessions above and records what it was given.
// `script` lets a caller program the session before it is handed to the client under test;
// `counters()` stays readable after that client closed it.
class FakeContext final : public tls::Context {
public:
    std::unique_ptr<tls::Session> create(FdGuard socket) override {
        // The descriptor a transport reports is the session's, and an event loop registers exactly
        // that one: a session that named a number of its own would have the client watching a
        // descriptor nothing owns. It gets the socket it was handed, and this class keeps the
        // socket open for as long as it lives -- the session never closes it, and the layers above
        // still refer to it after the record layer is gone.
        const NativeSocket descriptor = socket.release();
        accepted.push_back(descriptor);
        auto session = std::make_unique<FakeSession>(counters_, descriptor);
        if (script != nullptr) {
            script(*session);
        }
        return session;
    }

    const tls::Capabilities& capabilities() const noexcept override { return capabilities_; }

    std::string_view provider() const noexcept override { return "fake"; }

    SessionCounters& counters() noexcept { return counters_; }

    std::function<void(FakeSession&)> script;
    std::vector<NativeSocket> accepted;

private:
    tls::Capabilities capabilities_{};
    SessionCounters counters_;
};

// A listener nothing accepts from: the dial completes through the backlog and every byte above
// the socket is answered by the scripted record layer, so no peer is needed to reach the client
// code under test.
class SilentListener {
public:
    SilentListener() : fd_(make_silent_listener()) {
        if (!is_valid_native_socket(fd_.get())) {
            return;
        }
        const Expected<std::uint16_t> bound = bound_port(fd_.get());
        if (bound.has_value()) {
            port_ = bound.value();
        }
    }

    std::uint16_t port() const noexcept { return port_; }

private:
    static FdGuard make_silent_listener() {
        Expected<FdGuard> created = create_tcp_listener("127.0.0.1", 0);
        if (!created.has_value()) {
            return FdGuard(INVALID_NATIVE_SOCKET);
        }
        return std::move(created.value());
    }

    FdGuard fd_;
    std::uint16_t port_ = 0;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_TLS_SCRIPTED_SESSION_HPP
