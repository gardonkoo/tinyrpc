#include "test_socket_compat.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace protocol_session_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;
using tinyrpc::rpc::RpcServer;

// What a peer with no client library can do to a running session: every frame here is
// well formed on its own, and what is under test is what the server does with it in the
// state that session is in. Two verdicts are allowed, and both are asserted:
//
//   * ignored  - the frame is dropped and the session keeps serving, which is what a race
//                between a cancel and a message looks like from the inside;
//   * fatal    - the session is closed with no answer, because the peer said something no
//                implementation writes and nothing can be inferred from it.
//
// A matrix that only asserted "no crash" would pass while a dropped STREAM_MESSAGE killed
// the connection, so every ignorable case ends with a PING the same socket has to answer.
class ProtocolSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        RpcServer::Options options;
        // A stream handler blocks between messages, so it needs workers of its own.
        options.worker_count = 2;
        server_ = std::make_unique<RpcServer>(reactor_, std::move(options));
        ASSERT_TRUE(
            server_
                ->register_service("Echo",
                                   [](std::string_view, BufferView request) -> Expected<Buffer> {
                                       Buffer response;
                                       response.append(request);
                                       return response;
                                   })
                .has_value());
        const Expected<void> chat =
            server_->register_stream_service("Chat", [](RpcServer::ServerStream stream) {
                Buffer incoming;
                for (;;) {
                    const Expected<bool> next = stream.recv(incoming);
                    if (!next) {
                        (void)stream.fail(next.error());
                        return;
                    }
                    if (!next.value()) {
                        break;
                    }
                    Buffer reply;
                    reply.append(std::string_view("echo:"));
                    reply.append(incoming.view());
                    if (!stream.send(reply.view())) {
                        return;
                    }
                }
                (void)stream.finish();
            });
        ASSERT_TRUE(chat.has_value());
        ASSERT_TRUE(reactor_.open().has_value());
        ASSERT_TRUE(server_->start("127.0.0.1", 0).has_value());
        loop_ = std::thread([this] { (void)reactor_.run(); });
    }

    void TearDown() override {
        reactor_.stop();
        if (loop_.joinable()) {
            loop_.join();
        }
        server_->stop();
    }

    std::uint16_t port() const { return server_->port(); }

    // Reads one frame, or reports CONNECTION_CLOSED when the peer hung up first. The frame's
    // payload points into `storage`, so the caller owns it and keeps it alive for as long as
    // it looks at the frame.
    static Expected<tinyrpc::codec::Frame> read_frame(int fd, Buffer& storage) {
        for (int attempt = 0; attempt < 40; ++attempt) {
            const auto decoded = tinyrpc::codec::decode_frame(storage.view());
            if (decoded.has_value()) {
                return decoded.value();
            }
            if (decoded.error() != ErrorCode::TRUNCATED) {
                return decoded.error();
            }
            pollfd pending{};
            pending.fd = fd;
            pending.events = POLLIN;
            if (tinyrpc::test::poll(&pending, 1, 50) <= 0) {
                continue;
            }
            std::uint8_t chunk[512];
            const ssize_t received = tinyrpc::test::recv_bytes(fd, chunk, sizeof(chunk), 0);
            if (received <= 0) {
                return ErrorCode::CONNECTION_CLOSED;
            }
            storage.append(BufferView(chunk, static_cast<std::size_t>(received)));
        }
        return ErrorCode::CONNECTION_TIMEOUT;
    }

    static void write_frame(int fd, const tinyrpc::codec::FrameHeader& header, BufferView service,
                            BufferView method, BufferView payload) {
        Buffer encoded;
        ASSERT_TRUE(
            tinyrpc::codec::encode_frame(header, service, method, payload, encoded).has_value());
        ASSERT_EQ(tinyrpc::test::send_bytes(fd, encoded.data(), encoded.size(),
                                            tinyrpc::SEND_NO_SIGNAL_FLAGS),
                  static_cast<ssize_t>(encoded.size()));
    }

    // A frame the encoder refuses to write, assembled by hand: that is the only way to
    // reach the "no implementation writes this" half of the matrix. Both sizes fit in one
    // varint byte here, which is the layout the decoder expects for these small strings.
    static void write_hand_built(int fd, const tinyrpc::codec::FrameHeader& header,
                                 std::string_view service = {}, std::string_view method = {},
                                 BufferView payload = BufferView{}) {
        std::vector<std::uint8_t> bytes(
            tinyrpc::codec::frame_total_size(service.size(), method.size(), payload.size()), 0);
        tinyrpc::codec::FrameHeader announced = header;
        announced.frame_size = static_cast<std::uint32_t>(bytes.size());
        tinyrpc::codec::encode_frame_header(announced, bytes.data());
        std::size_t offset = tinyrpc::RPC_FRAME_HEADER_SIZE;
        bytes[offset++] = static_cast<std::uint8_t>(service.size());
        std::copy(service.begin(), service.end(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        offset += service.size();
        bytes[offset++] = static_cast<std::uint8_t>(method.size());
        std::copy(method.begin(), method.end(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        offset += method.size();
        std::copy(payload.data(), payload.data() + payload.size(),
                  bytes.begin() + static_cast<std::ptrdiff_t>(offset));
        ASSERT_TRUE(
            tinyrpc::codec::seal_frame(tinyrpc::MutableBufferView(bytes.data(), bytes.size()))
                .has_value());
        ASSERT_EQ(tinyrpc::test::send_bytes(fd, bytes.data(), bytes.size(),
                                            tinyrpc::SEND_NO_SIGNAL_FLAGS),
                  static_cast<ssize_t>(bytes.size()));
    }

    // Ends every ignorable case: the same socket has to still answer a ping, which is the
    // property "ignored and the session survives" actually means.
    bool still_serves_a_ping(int fd) {
        std::uint8_t range[tinyrpc::RPC_PING_PAYLOAD_SIZE];
        tinyrpc::codec::encode_version_range(
            tinyrpc::codec::ProtocolVersionRange{tinyrpc::RPC_PROTOCOL_VERSION_MIN,
                                                 tinyrpc::RPC_PROTOCOL_VERSION_MAX},
            range);
        tinyrpc::codec::FrameHeader ping;
        ping.type = tinyrpc::codec::MessageType::PING;
        ping.request_id = 1001;
        write_frame(fd, ping, BufferView{}, BufferView{}, BufferView(range, sizeof(range)));
        Buffer inbox;
        const auto answer = read_frame(fd, inbox);
        return answer.has_value() && answer.value().header.status == tinyrpc::codec::RpcStatus::OK;
    }

    // The other verdict: the server hung up without answering anything.
    static bool closed_without_answer(int fd) {
        Buffer inbox;
        const auto answer = read_frame(fd, inbox);
        return !answer.has_value() && answer.error() == ErrorCode::CONNECTION_CLOSED;
    }

    DefaultReactor reactor_;
    std::unique_ptr<RpcServer> server_;
    std::thread loop_;
};

TEST_F(ProtocolSessionTest, DropsAMessageForAStreamThatWasNeverOpened) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader message;
    message.type = tinyrpc::codec::MessageType::STREAM_MESSAGE;
    message.request_id = 77;
    write_frame(fd, message, BufferView{}, BufferView{}, BufferView("late", 4));

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, DropsAnEndForAStreamThatWasNeverOpened) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader end;
    end.type = tinyrpc::codec::MessageType::STREAM_END;
    end.request_id = 78;
    end.status = tinyrpc::codec::RpcStatus::OK;
    write_frame(fd, end, BufferView{}, BufferView{}, BufferView{});

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, DropsACreditGrantForAStreamThatWasNeverOpened) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    // A credit grant for a stream nobody opened must not reach into another stream's
    // window, and must not be treated as an error either: it is the shape a crossed
    // cancel leaves behind.
    std::uint8_t credit[tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE];
    tinyrpc::codec::encode_window_update(4096, credit);
    tinyrpc::codec::FrameHeader update;
    update.type = tinyrpc::codec::MessageType::STREAM_WINDOW_UPDATE;
    update.request_id = 79;
    write_frame(fd, update, BufferView{}, BufferView{}, BufferView(credit, sizeof(credit)));

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, DropsACancelForAnIdThatWasNeverInFlight) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader cancel;
    cancel.type = tinyrpc::codec::MessageType::STREAM_CANCEL;
    cancel.request_id = 80;
    write_frame(fd, cancel, BufferView{}, BufferView{}, BufferView{});

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, AnswersTheSameIdButLeavesASecondCancelAlone) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader cancel;
    cancel.type = tinyrpc::codec::MessageType::STREAM_CANCEL;
    cancel.request_id = 81;
    write_frame(fd, cancel, BufferView{}, BufferView{}, BufferView{});
    // The second one finds nothing to cancel, which is the state a retry left behind
    // rather than a reason to hang up.
    write_frame(fd, cancel, BufferView{}, BufferView{}, BufferView{});

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, DropsAMessageAfterThePeerEndedItsStream) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader start;
    start.type = tinyrpc::codec::MessageType::STREAM_START;
    start.request_id = 82;
    write_frame(fd, start, BufferView("Chat"), BufferView("Chat"), BufferView{});

    tinyrpc::codec::FrameHeader end;
    end.type = tinyrpc::codec::MessageType::STREAM_END;
    end.request_id = 82;
    end.status = tinyrpc::codec::RpcStatus::OK;
    write_frame(fd, end, BufferView{}, BufferView{}, BufferView{});
    // The handler still has to answer the END, so the peer reads it before sending the late
    // message; that ordering is what makes this a state rather than a race.
    Buffer inbox;
    const auto finished = read_frame(fd, inbox);
    ASSERT_TRUE(finished.has_value()) << std::string(tinyrpc::to_string(finished.error()));
    EXPECT_EQ(finished.value().header.type, tinyrpc::codec::MessageType::STREAM_END);

    tinyrpc::codec::FrameHeader late;
    late.type = tinyrpc::codec::MessageType::STREAM_MESSAGE;
    late.request_id = 82;
    write_frame(fd, late, BufferView{}, BufferView{}, BufferView("late", 4));

    EXPECT_TRUE(still_serves_a_ping(fd));
}

TEST_F(ProtocolSessionTest, IgnoresASecondStartForAnOpenIdAndKeepsTheFirst) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    tinyrpc::codec::FrameHeader start;
    start.type = tinyrpc::codec::MessageType::STREAM_START;
    start.request_id = 83;
    write_frame(fd, start, BufferView("Chat"), BufferView("Chat"), BufferView{});
    // The same id again: replacing the registry entry would leave the first stream running
    // with no way to answer it, so the second START is dropped instead.
    write_frame(fd, start, BufferView("Chat"), BufferView("Chat"), BufferView{});

    // The first stream is untouched: a message on the id is still answered.
    tinyrpc::codec::FrameHeader message;
    message.type = tinyrpc::codec::MessageType::STREAM_MESSAGE;
    message.request_id = 83;
    write_frame(fd, message, BufferView{}, BufferView{}, BufferView("hi", 2));
    Buffer inbox;
    const auto answer = read_frame(fd, inbox);
    ASSERT_TRUE(answer.has_value()) << std::string(tinyrpc::to_string(answer.error()));
    EXPECT_EQ(answer.value().header.type, tinyrpc::codec::MessageType::STREAM_MESSAGE);
    EXPECT_EQ(answer.value().payload.as_string_view(), "echo:hi");

    tinyrpc::codec::FrameHeader end;
    end.type = tinyrpc::codec::MessageType::STREAM_END;
    end.request_id = 83;
    end.status = tinyrpc::codec::RpcStatus::OK;
    write_frame(fd, end, BufferView{}, BufferView{}, BufferView{});
}

TEST_F(ProtocolSessionTest, ClosesTheSessionOnAMessageTypeTheVersionDoesNotDefine) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    // Type 9 is past the last type this version defines. The encoder will not write it, so
    // it is assembled by hand: a peer that invents a type is a peer whose answers cannot be
    // read, and the session is closed rather than guessed at.
    tinyrpc::codec::FrameHeader invented;
    invented.type = static_cast<tinyrpc::codec::MessageType>(9);
    invented.request_id = 84;
    write_hand_built(fd, invented);

    EXPECT_TRUE(closed_without_answer(fd));
}

TEST_F(ProtocolSessionTest, ClosesTheSessionOnACompressedControlFrame) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    // Only a request or a stream message may arrive compressed: a control frame that claims
    // a compressed body would have to be answered from bytes nobody compressed.
    tinyrpc::codec::FrameHeader end;
    end.type = tinyrpc::codec::MessageType::STREAM_END;
    end.request_id = 85;
    end.status = tinyrpc::codec::RpcStatus::OK;
    end.flags = static_cast<std::uint8_t>(tinyrpc::codec::FrameFlags::COMPRESSED);

    // The encoder refuses a compressed END, so the frame is assembled by hand: that shape
    // only ever comes from a peer, and it is exactly the one the guard has to refuse.
    write_hand_built(fd, end, {}, {}, BufferView("body", 4));

    EXPECT_TRUE(closed_without_answer(fd));
}

TEST_F(ProtocolSessionTest, ClosesTheSessionOnAMessageThatCarriesRouting) {
    auto socket = tinyrpc::connect_tcp("127.0.0.1", port(), 1000);
    ASSERT_TRUE(socket.has_value());
    const int fd = socket->get();

    // A stream message names its stream by id and nothing else. The encoder refuses this
    // shape, so it is assembled by hand.
    tinyrpc::codec::FrameHeader routed;
    routed.type = tinyrpc::codec::MessageType::STREAM_MESSAGE;
    routed.request_id = 86;
    write_hand_built(fd, routed, "Chat", "Chat");

    EXPECT_TRUE(closed_without_answer(fd));
}

}  // namespace protocol_session_test
