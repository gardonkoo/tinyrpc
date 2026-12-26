// What the accept path charges for a socket, at the seam the connection reads it through: bytes
// in, the verdict on them, and the boundary between transfers. The governance side of the same
// seam is exercised where it is implemented; this file is about the connection honouring it.
#include "tinyrpc/net/admission.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "scripted_transport.hpp"
#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/connection.hpp"
#include "tinyrpc/net/connection_manager.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::codec::Frame;
using tinyrpc::codec::FrameHeader;
using tinyrpc::codec::MessageType;
using tinyrpc::test::ScriptedTransport;

// Records what it is asked and answers what the test told it to. A real one weighs bytes and
// clocks against a policy; the connection must behave the same either way, and the answers are
// the only thing it can act on.
class FakeAdmission final : public tinyrpc::net::AdmissionAccounting {
public:
    bool admit_request() override { return admit_requests; }

    bool note_read(std::uint64_t bytes) override {
        reads.push_back(bytes);
        return reads.size() <= reads_within_budget;
    }

    void restart_read_window() override { ++restarts; }

    std::vector<std::uint64_t> reads;
    // Reads that are still within budget. Roomy by default; a test that wants a refusal sets it
    // to zero, which makes the very first read already too much.
    std::size_t reads_within_budget = 64;
    int restarts = 0;
    bool admit_requests = true;
};

int errc(std::errc value) {
    return static_cast<int>(value);
}

struct ReadStep {
    std::ptrdiff_t result = 0;
    int error = 0;
    std::string bytes;
};

class NullEventHandler final : public tinyrpc::EventHandler {
public:
    bool handle_read() override { return true; }
    bool handle_write() override { return true; }
    void handle_error() override {}
    tinyrpc::NativeSocket fd() const override { return tinyrpc::INVALID_NATIVE_SOCKET; }
};

std::string encode_request(std::uint64_t request_id, std::string_view payload) {
    tinyrpc::Buffer encoded;
    FrameHeader header;
    header.type = MessageType::UNARY_REQUEST;
    header.request_id = request_id;
    const auto result =
        tinyrpc::codec::encode_frame(header, "echo", "say", tinyrpc::BufferView(payload), encoded);
    EXPECT_TRUE(result.has_value());
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

tinyrpc::Connection::FrameHandler ignore_frames() {
    return [](tinyrpc::Connection&, const Frame&) { return true; };
}

// One Connection over a scripted transport. The descriptor behind it is real so the reactor can
// arm and disarm it; only the read and write syscalls are faked.
class AdmissionConnectionTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET,
                                        tinyrpc::INVALID_NATIVE_SOCKET};
        ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
        socket_.reset(fds[0]);
        peer_.reset(fds[1]);
        driver_ = std::make_unique<::tinyrpc::net::internal::ReactorIoDriver>(reactor_);
        ASSERT_TRUE(reactor_
                        .add(socket_.get(), &registration_,
                             tinyrpc::EventMask::READABLE | tinyrpc::EventMask::EDGE)
                        .has_value());
        auto transport = std::make_unique<ScriptedTransport>();
        transport->set_fd(socket_.get());
        transport->set_read([this](tinyrpc::MutableBufferView room) { return take_read(room); });
        transport->set_write(
            [](tinyrpc::BufferView source) { return static_cast<std::ptrdiff_t>(source.size()); });
        transport_ = std::move(transport);
    }

    void TearDown() override {
        connection_.reset();
        if (socket_.valid()) {
            (void)reactor_.remove(socket_.get());
        }
    }

    tinyrpc::Connection& make_connection() {
        connection_ = std::make_unique<tinyrpc::Connection>(*driver_, std::move(transport_),
                                                            kConnectionId, ignore_frames());
        connection_->set_admission(admission_);
        return *connection_;
    }

    std::ptrdiff_t take_read(tinyrpc::MutableBufferView room) {
        if (reads_.empty()) {
            tinyrpc::test::set_socket_error(errc(std::errc::resource_unavailable_try_again));
            return -1;
        }
        const ReadStep step = std::move(reads_.front());
        reads_.pop_front();
        if (step.result > 0 && !step.bytes.empty()) {
            const std::size_t count = std::min(static_cast<std::size_t>(step.result), room.size());
            std::memcpy(room.data(), step.bytes.data(), count);
        }
        tinyrpc::test::set_socket_error(step.error);
        return step.result;
    }

    static constexpr std::uint64_t kConnectionId = 11;

    tinyrpc::DefaultReactor reactor_;
    std::unique_ptr<::tinyrpc::net::internal::ReactorIoDriver> driver_;
    NullEventHandler registration_;
    tinyrpc::FdGuard socket_;
    tinyrpc::FdGuard peer_;
    std::unique_ptr<tinyrpc::Transport> transport_;
    std::unique_ptr<tinyrpc::Connection> connection_;
    std::shared_ptr<FakeAdmission> admission_ = std::make_shared<FakeAdmission>();
    std::deque<ReadStep> reads_;
};

TEST_F(AdmissionConnectionTest, ReportsEachReadAndTheBoundaryBeforeIt) {
    tinyrpc::Connection& connection = make_connection();
    const std::string request = encode_request(1, "hello");
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(request.size()), 0, request});
    reads_.push_back(ReadStep{-1, errc(std::errc::resource_unavailable_try_again), {}});

    ASSERT_TRUE(connection.handle_read());
    // One read event, reported with the bytes it brought, and the window opened before it: the
    // connection was idle, so those bytes begin a transfer nothing was charged for yet.
    ASSERT_EQ(admission_->reads.size(), 1U);
    EXPECT_EQ(admission_->reads[0], request.size());
    EXPECT_EQ(admission_->restarts, 1);

    // The peer going quiet is not a transfer either, and nothing is charged for a read that
    // brought nothing.
    ASSERT_TRUE(connection.handle_read());
    EXPECT_EQ(admission_->reads.size(), 1U);
    EXPECT_EQ(admission_->restarts, 2);
}

TEST_F(AdmissionConnectionTest, DoesNotRestartTheWindowInsideOneTransfer) {
    tinyrpc::Connection& connection = make_connection();
    const std::string request = encode_request(2, "a payload long enough to arrive in two reads");
    const std::size_t split = request.size() / 2;
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(split), 0, request.substr(0, split)});
    reads_.push_back(ReadStep{-1, errc(std::errc::resource_unavailable_try_again), {}});

    ASSERT_TRUE(connection.handle_read());
    // Half a frame is buffered: the bytes that follow belong to the same transfer, so the budget
    // keeps running instead of being reset by the peer that is trickling.
    EXPECT_EQ(admission_->restarts, 1);
    ASSERT_EQ(admission_->reads.size(), 1U);

    reads_.push_back(
        ReadStep{static_cast<std::ptrdiff_t>(request.size() - split), 0, request.substr(split)});
    reads_.push_back(ReadStep{-1, errc(std::errc::resource_unavailable_try_again), {}});
    ASSERT_TRUE(connection.handle_read());
    EXPECT_EQ(admission_->restarts, 1);
    ASSERT_EQ(admission_->reads.size(), 2U);
    EXPECT_EQ(admission_->reads[0] + admission_->reads[1], request.size());
}

TEST_F(AdmissionConnectionTest, ClosesAConnectionThatFallsBehindItsReadBudget) {
    admission_->reads_within_budget = 0;
    tinyrpc::Connection& connection = make_connection();
    const std::string request = encode_request(3, "slow");
    reads_.push_back(ReadStep{static_cast<std::ptrdiff_t>(request.size()), 0, request});

    EXPECT_FALSE(connection.handle_read());
    EXPECT_TRUE(connection.closed());
    // The frame was never handed on: a verdict against the peer is not a verdict about its
    // request, and answering half a conversation would only invite more of it.
    EXPECT_EQ(connection.frames_received(), 0U);
}

// The accept path, which is where the charge is taken and where refusing has to happen before a
// handshake turns an accepted socket into work.
TEST(ConnectionManagerAdmissionTest, RefusesASocketTheHookDoesNotAdmit) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    tinyrpc::ConnectionManager::Options options;
    int asked = 0;
    options.admission_factory =
        [&asked](std::string_view) -> std::shared_ptr<tinyrpc::net::AdmissionAccounting> {
        ++asked;
        return nullptr;
    };
    tinyrpc::ConnectionManager manager(reactor, ignore_frames(), options);
    ASSERT_TRUE(manager.start_shared(0).has_value());

    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    tinyrpc::FdGuard near_side(fds[0]);
    tinyrpc::FdGuard far_side(fds[1]);
    const auto adopted = manager.adopt(std::move(near_side));
    ASSERT_FALSE(adopted.has_value());
    EXPECT_EQ(adopted.error(), ErrorCode::RESOURCE_EXHAUSTED);
    EXPECT_EQ(asked, 1);
    EXPECT_EQ(manager.rejected_count(), 1U);
    EXPECT_EQ(manager.connection_count(), 0U);
}

TEST(ConnectionManagerAdmissionTest, KeepsTheChargeUntilTheConnectionEnds) {
    tinyrpc::DefaultReactor reactor;
    ASSERT_TRUE(reactor.open().has_value());
    auto admission = std::make_shared<FakeAdmission>();
    std::weak_ptr<FakeAdmission> alive = admission;
    tinyrpc::ConnectionManager::Options options;
    // Held weakly so the test can tell who owns the charge: the manager must not keep it alive
    // on its own, only the connection may.
    options.admission_factory =
        [weak = alive](std::string_view) -> std::shared_ptr<tinyrpc::net::AdmissionAccounting> {
        return weak.lock();
    };
    tinyrpc::ConnectionManager manager(reactor, ignore_frames(), options);
    ASSERT_TRUE(manager.start_shared(0).has_value());

    tinyrpc::NativeSocket fds[2] = {tinyrpc::INVALID_NATIVE_SOCKET, tinyrpc::INVALID_NATIVE_SOCKET};
    ASSERT_TRUE(tinyrpc::test::socket_pair(fds[0], fds[1]));
    tinyrpc::FdGuard near_side(fds[0]);
    tinyrpc::FdGuard far_side(fds[1]);
    ASSERT_TRUE(manager.adopt(std::move(near_side)).has_value());
    EXPECT_EQ(manager.connection_count(), 1U);
    admission.reset();
    ASSERT_FALSE(alive.expired());

    // Releasing is not a call somebody has to remember: the connection holds the last reference,
    // so every path that ends it gives the charge back.
    manager.stop();
    EXPECT_TRUE(alive.expired());
    EXPECT_EQ(manager.connection_count(), 0U);
}

}  // namespace
