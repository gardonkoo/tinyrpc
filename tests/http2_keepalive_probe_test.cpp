// The HTTP/2 keepalive probe: a connection quiet for keepalive_probe_ms is asked, with a PING,
// whether it is still there, and closed if the acknowledgement does not come back within
// keepalive_probe_timeout_ms. The point of the probe is the case the idle sweep cannot answer --
// a peer that died holds its socket open, and a peer that is alive has nothing to say -- so the
// peers here answer only when a case tells them to, which the shipped client will not do.
#include <cstdint>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "raw_h2_peer.hpp"
#include "server_harness.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::http2::Http2Server;
using tinyrpc::test::eventually;
using tinyrpc::test::RawH2Peer;
using tinyrpc::test::ServerHarness;

class Http2KeepaliveProbeTest : public ::testing::Test {
protected:
    void start_server(std::uint32_t probe_ms, std::uint32_t probe_timeout_ms,
                      std::uint32_t idle_ms) {
        ServerHarness::Config config;
        config.server.keepalive_probe_ms = probe_ms;
        config.server.keepalive_probe_timeout_ms = probe_timeout_ms;
        config.server.idle_timeout_ms = idle_ms;
        config.configure = [](Http2Server& server) { ::tinyrpc::test::route_echo(server); };
        ASSERT_TRUE(harness_.start(std::move(config)).has_value());
    }

    Http2Server& server() { return harness_.server(); }

    // Connects and completes the handshake, so the cases below differ only in how the peer
    // behaves once the connection is live. The guard is handed back rather than the bare handle:
    // it owns the descriptor, and every case needs it open for the whole of the test.
    tinyrpc::FdGuard connect_raw() {
        auto socket = tinyrpc::connect_tcp("127.0.0.1", harness_.port(), 1000);
        EXPECT_TRUE(socket.has_value());
        if (!socket.has_value()) {
            return tinyrpc::FdGuard();
        }
        RawH2Peer peer(socket->get());
        EXPECT_TRUE(peer.handshake());
        EXPECT_TRUE(eventually([this] { return server().connection_count() == 1; }));
        return std::move(*socket);
    }

    // The harness stops the reactor and joins it before it tears the server down, which is the
    // only order that does not leave the loop dispatching into a destroyed connection.
    ServerHarness harness_;
};

TEST_F(Http2KeepaliveProbeTest, ProbesAQuietConnectionThatAnswers) {
    // The probe timeout is several ticks wide on purpose: the probe rides the 100 ms idle tick, so
    // a peer that answers promptly can still land one tick after the probe went out. At 100 ms the
    // answer and the deadline share a boundary, and on a loaded runner that boundary is a coin
    // toss. The strict deadline has its own case below, at the value it is about.
    start_server(100, 500, 5000);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    // Several probes, and the wait is on the count rather than on a fixed window: an answer resets
    // the quiet clock, so the next probe is one or two ticks later and a 600 ms pump put "at least
    // three" on the scheduler's mercy -- it yielded five probes on an idle machine and two when the
    // rest of the suite was sharing the box.
    EXPECT_TRUE(peer.pump_until([this] { return server().probes_sent() >= 3U; }));
    EXPECT_GE(server().probes_sent(), 3U);
    EXPECT_EQ(server().probe_timeouts(), 0U);
    EXPECT_EQ(server().connection_count(), 1U);
}

TEST_F(Http2KeepaliveProbeTest, ClosesAPeerThatStopsAnswering) {
    start_server(100, 100, 5000);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    // The probe goes out and nothing comes back, which is what a half open socket looks like from
    // the endpoint's side of the wire.
    (void)peer.pump(150, false);

    EXPECT_TRUE(eventually([this] { return server().probe_timeouts() == 1; }));
    EXPECT_TRUE(eventually([this] { return server().connection_count() == 0; }));

    bool closed = false;
    (void)peer.pump(1500, false, &closed);
    EXPECT_TRUE(closed);
}

TEST_F(Http2KeepaliveProbeTest, KeepsAQuietConnectionOffTheIdleSweep) {
    // The idle timeout is shorter than the stretch this case covers on purpose: a peer that
    // answers every probe is saying it is there, so the sweep starts over from the answer and
    // never fires. "Keepalive" has to mean the connection stays, not that it is closed later.
    // The probe timeout is again several ticks wide; the sweep, not the deadline, is the clock
    // this case is about.
    start_server(100, 500, 300);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    // The stretch stays a stretch -- three idle timeouts of quiet, all answered -- and only the
    // count of probes waits on the counter, for the reason given in the case above.
    (void)peer.pump(900, true);
    EXPECT_EQ(server().connection_count(), 1U);
    EXPECT_EQ(server().probe_timeouts(), 0U);
    EXPECT_TRUE(peer.pump_until([this] { return server().probes_sent() >= 3U; }));
    EXPECT_GE(server().probes_sent(), 3U);
}

TEST_F(Http2KeepaliveProbeTest, LetsTheProbeSettleAConnectionBeforeTheSweepDoes) {
    // The sweep and the probe are two verdicts about the same silence and must not race for it. A
    // connection with a probe in flight is waiting on evidence, and the answer may already be in
    // the socket with the reactor only late in reading it; closing it at the idle deadline would
    // report a dead peer on evidence nobody waited for. The idle timeout is shorter than the probe
    // deadline on purpose: a peer that never answers is then closed by the deadline this case is
    // about, and probe_timeouts() says which verdict ran.
    start_server(100, 900, 300);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    EXPECT_TRUE(eventually([this] { return server().connection_count() == 0; }));
    EXPECT_GE(server().probes_sent(), 1U);
    EXPECT_EQ(server().probe_timeouts(), 1U);
}

TEST_F(Http2KeepaliveProbeTest, LeavesTheIdleSweepToItselfWhenProbingIsOff) {
    // The default: no probe at all, and the idle sweep keeps exactly the reach it always had.
    start_server(0, 100, 200);
    auto socket = connect_raw();
    ASSERT_TRUE(socket.valid());

    RawH2Peer peer(socket.get());
    (void)peer.pump(200, true);

    EXPECT_TRUE(eventually([this] { return server().connection_count() == 0; }));
    EXPECT_EQ(server().probes_sent(), 0U);
    EXPECT_EQ(server().probe_timeouts(), 0U);

    bool closed = false;
    (void)peer.pump(1500, true, &closed);
    EXPECT_TRUE(closed);
}

}  // namespace
