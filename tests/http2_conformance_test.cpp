// The rules a peer has to keep: which stream identifiers may be used, where a header list
// stops being a request, and which of the two size budgets a body meets first.
//
// The header-list cases are pure functions and run without a socket, because each one is a
// single rule from RFC 9113 section 8. The stream cases need a real connection: the verdict is
// a GOAWAY or a RST_STREAM, and only a socket can show that the peer learns it.
#include "test_socket_compat.hpp"
#include "tinyrpc/http2/headers.hpp"

#include <cerrno>  // IWYU pragma: keep
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http2/frame.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/http2/hpack.hpp"
#include "tinyrpc/http2/server.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/socket.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace {

using tinyrpc::BufferView;
using tinyrpc::DefaultReactor;
using tinyrpc::Expected;
using tinyrpc::http2::append_frame;
using tinyrpc::http2::CLIENT_PREFACE;
using tinyrpc::http2::FLAG_ACK;
using tinyrpc::http2::FLAG_END_HEADERS;
using tinyrpc::http2::FLAG_END_STREAM;
using tinyrpc::http2::FRAME_HEADER_SIZE;
using tinyrpc::http2::FrameError;
using tinyrpc::http2::FrameHeader;
using tinyrpc::http2::FrameType;
using tinyrpc::http2::GoAway;
using tinyrpc::http2::GRPC_PREFIX_SIZE;
using tinyrpc::http2::GrpcReply;
using tinyrpc::http2::GrpcRequest;
using tinyrpc::http2::HeaderField;
using tinyrpc::http2::HpackDecoder;
using tinyrpc::http2::HpackEncoder;
using tinyrpc::http2::Http2Server;
using tinyrpc::http2::make_settings_ack;
using tinyrpc::http2::make_settings_frame;
using tinyrpc::http2::make_window_update;
using tinyrpc::http2::parse_frame_header;
using tinyrpc::http2::parse_goaway;
using tinyrpc::http2::parse_request_head;
using tinyrpc::http2::parse_rst_stream;
using tinyrpc::http2::RequestHead;

using Fields = std::vector<std::pair<std::string, std::string>>;

// The header list a well formed gRPC request carries, which every refusal case perturbs by one
// field: a test that changed two things at once would not say which rule answered.
Fields request_fields() {
    return Fields{{":method", "POST"},
                  {":scheme", "http"},
                  {":path", "/echo/Echo"},
                  {":authority", "127.0.0.1"},
                  {"content-type", "application/grpc"},
                  {"te", "trailers"}};
}

std::vector<HeaderField> decode_all(const Fields& fields) {
    std::vector<HeaderField> decoded;
    decoded.reserve(fields.size());
    for (const auto& [name, value] : fields) {
        decoded.push_back(HeaderField{name, value});
    }
    return decoded;
}

Fields replace(Fields fields, std::string_view name, std::string_view value) {
    for (auto& [field_name, field_value] : fields) {
        if (field_name == name) {
            field_value = std::string(value);
            return fields;
        }
    }
    fields.emplace_back(std::string(name), std::string(value));
    return fields;
}

Fields append(Fields fields, std::string_view name, std::string_view value) {
    fields.emplace_back(std::string(name), std::string(value));
    return fields;
}

Fields without(Fields fields, std::string_view name) {
    for (auto iterator = fields.begin(); iterator != fields.end(); ++iterator) {
        if (iterator->first == name) {
            fields.erase(iterator);
            return fields;
        }
    }
    return fields;
}

// A client that speaks h2c by hand, so a test can send the frame a compliant client would
// never send.
class RawClient {
public:
    explicit RawClient(std::uint16_t port)
        : socket_(tinyrpc::connect_tcp("127.0.0.1", port, 1000)) {}

    bool connected() const { return socket_.has_value(); }

    tinyrpc::NativeSocket fd() const {
        return socket_.has_value() ? socket_->get() : tinyrpc::INVALID_NATIVE_SOCKET;
    }

    bool handshake() {
        std::string bytes(CLIENT_PREFACE);
        bytes += make_settings_frame({}, 0);
        if (!write_raw(bytes)) {
            return false;
        }
        FrameHeader header;
        std::string payload;
        if (!read_frame(header, payload)) {
            return false;
        }
        if (header.type != FrameType::Settings || tinyrpc::http2::has_flag(header, FLAG_ACK)) {
            return false;
        }
        return write_raw(make_settings_ack());
    }

    bool write_raw(std::string_view bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t sent = tinyrpc::test::send_bytes(
                fd(), bytes.data() + offset, bytes.size() - offset, tinyrpc::SEND_NO_SIGNAL_FLAGS);
            if (sent > 0) {
                offset += static_cast<std::size_t>(sent);
                continue;
            }
            if (sent < 0 && errno == EINTR) {
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait(POLLOUT)) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

    bool read_frame(FrameHeader& header, std::string& payload) {
        if (buffer_.size() < FRAME_HEADER_SIZE && !fill(FRAME_HEADER_SIZE)) {
            return false;
        }
        const auto parsed = parse_frame_header(BufferView(buffer_));
        if (!parsed.has_value()) {
            return false;
        }
        header = parsed.value();
        if (!fill(FRAME_HEADER_SIZE + header.length)) {
            return false;
        }
        payload = buffer_.substr(FRAME_HEADER_SIZE, header.length);
        buffer_.erase(0, FRAME_HEADER_SIZE + header.length);
        return true;
    }

    // Sends a header block as a single HEADERS frame.
    bool send_headers(std::uint32_t stream, const Fields& fields, std::uint8_t extra_flags = 0) {
        std::string frame;
        append_frame(frame, FrameType::Headers, FLAG_END_HEADERS | extra_flags, stream,
                     encoder_.encode(fields));
        return write_raw(frame);
    }

    bool send_data(std::uint32_t stream, std::string_view body, std::uint8_t extra_flags = 0) {
        std::string frame;
        append_frame(frame, FrameType::Data, extra_flags, stream, body);
        return write_raw(frame);
    }

    // Reads until the peer hangs up, and reports the GOAWAY that came first: a server that
    // drops the connection without one leaves the peer guessing, which is the finding.
    std::optional<GoAway> wait_for_goaway() {
        for (;;) {
            FrameHeader header;
            std::string payload;
            if (!read_frame(header, payload)) {
                return std::nullopt;
            }
            if (header.type != FrameType::GoAway) {
                if (header.type == FrameType::Settings &&
                    !tinyrpc::http2::has_flag(header, FLAG_ACK)) {
                    (void)write_raw(make_settings_ack());
                }
                continue;
            }
            const auto parsed = parse_goaway(BufferView(payload));
            if (!parsed.has_value()) {
                return std::nullopt;
            }
            return parsed.value();
        }
    }

    // The first frame of one of the given types, with everything before it skipped.
    std::optional<std::pair<FrameHeader, std::string>> wait_for(FrameType type) {
        for (;;) {
            FrameHeader header;
            std::string payload;
            if (!read_frame(header, payload)) {
                return std::nullopt;
            }
            if (header.type == FrameType::Settings && !tinyrpc::http2::has_flag(header, FLAG_ACK)) {
                (void)write_raw(make_settings_ack());
                continue;
            }
            if (header.type != type) {
                continue;
            }
            return std::make_pair(header, payload);
        }
    }

    Fields decode_block(std::string_view payload) {
        const auto decoded = decoder_.decode(BufferView(payload));
        if (!decoded.has_value()) {
            return {};
        }
        Fields fields;
        for (const HeaderField& field : decoded.value()) {
            fields.emplace_back(field.name, field.value);
        }
        return fields;
    }

private:
    bool wait(short events) {
        pollfd pending{};
        pending.fd = fd();
        pending.events = events;
        return tinyrpc::test::poll(&pending, 1, 2000) > 0;
    }

    bool fill(std::size_t want) {
        while (buffer_.size() < want) {
            char chunk[4096];
            const ssize_t received = tinyrpc::test::recv_bytes(fd(), chunk, sizeof(chunk), 0);
            if (received > 0) {
                buffer_.append(chunk, static_cast<std::size_t>(received));
                continue;
            }
            if (received == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait(POLLIN)) {
                    return false;
                }
                continue;
            }
            return false;
        }
        return true;
    }

    Expected<tinyrpc::FdGuard> socket_;
    HpackEncoder encoder_;
    HpackDecoder decoder_;
    std::string buffer_;
};

std::string grpc_body(std::string_view message) {
    return tinyrpc::http2::encode_grpc_message(BufferView(message));
}

class HeaderRulesTest : public ::testing::Test {};

// The GOAWAY this client received, or a failure when it got none. Returning a value rather
// than an optional keeps every assertion below it on plain data: asserting `has_value()` and
// then dereferencing is the pattern the optional-access check cannot follow.
GoAway require_goaway(RawClient& client) {
    const auto goaway = client.wait_for_goaway();
    if (!goaway.has_value()) {
        ADD_FAILURE() << "the server closed the connection without a GOAWAY";
        return GoAway{};
    }
    return goaway.value();
}

// The frame of that type this client received, or a failure naming what was expected. Same
// reason as require_goaway: plain data below the call, so no assertion dereferences an optional.
std::pair<FrameHeader, std::string> require_frame(RawClient& client, FrameType type,
                                                  const char* what) {
    const auto frame = client.wait_for(type);
    if (!frame.has_value()) {
        ADD_FAILURE() << what;
        return {};
    }
    return frame.value();
}

TEST_F(HeaderRulesTest, ReadsAWellFormedRequestAndKeepsItsMetadata) {
    const auto head = parse_request_head(decode_all(request_fields()));
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head.value().method, "POST");
    EXPECT_EQ(head.value().path, "/echo/Echo");
    EXPECT_EQ(head.value().scheme, "http");
    EXPECT_EQ(head.value().authority, "127.0.0.1");
    EXPECT_EQ(head.value().content_type, "application/grpc");
    // What gRPC calls metadata, in arrival order, and without the `te` that the transport owns.
    ASSERT_EQ(head.value().metadata.size(), 1U);
    EXPECT_EQ(head.value().metadata[0].first, "content-type");
}

TEST_F(HeaderRulesTest, RefusesARepeatedPseudoHeader) {
    const auto head = parse_request_head(decode_all(append(request_fields(), ":path", "/other")));
    EXPECT_FALSE(head.has_value());
    EXPECT_EQ(head.error(), tinyrpc::ErrorCode::HTTP2_PROTOCOL_ERROR);
}

TEST_F(HeaderRulesTest, RefusesAPseudoHeaderAfterARegularField) {
    Fields fields{{":method", "POST"}, {"content-type", "application/grpc"}, {":path", "/x"}};
    EXPECT_FALSE(parse_request_head(decode_all(fields)).has_value());
}

TEST_F(HeaderRulesTest, RefusesAnUppercaseFieldName) {
    const auto head = parse_request_head(decode_all(append(request_fields(), "X-Trace", "1")));
    EXPECT_FALSE(head.has_value())
        << "RFC 9113 section 8.2.1 makes an uppercase name malformed, not something to fold";
}

TEST_F(HeaderRulesTest, RefusesAConnectionSpecificHeader) {
    for (std::string_view name : {"connection", "keep-alive", "transfer-encoding", "upgrade"}) {
        SCOPED_TRACE(std::string(name));
        EXPECT_FALSE(
            parse_request_head(decode_all(append(request_fields(), name, "x"))).has_value());
    }
}

TEST_F(HeaderRulesTest, AcceptsTeTrailersAndRefusesAnyOtherTe) {
    EXPECT_TRUE(parse_request_head(decode_all(request_fields())).has_value());
    const auto head = parse_request_head(decode_all(replace(request_fields(), "te", "gzip")));
    EXPECT_FALSE(head.has_value());
}

TEST_F(HeaderRulesTest, RefusesARequestWithoutItsRequiredPseudoHeaders) {
    for (std::string_view name : {":method", ":path", ":scheme"}) {
        SCOPED_TRACE(std::string(name));
        EXPECT_FALSE(parse_request_head(decode_all(without(request_fields(), name))).has_value());
    }
}

TEST_F(HeaderRulesTest, RefusesAPathThatIsNotAbsolute) {
    EXPECT_FALSE(parse_request_head(decode_all(replace(request_fields(), ":path", "echo/Echo")))
                     .has_value());
    EXPECT_FALSE(
        parse_request_head(decode_all(replace(request_fields(), ":path", ""))).has_value());
    // `*` is legal only for OPTIONS, which is not a gRPC call either.
    EXPECT_TRUE(parse_request_head(decode_all(replace(replace(request_fields(), ":path", "*"),
                                                      ":method", "OPTIONS")))
                    .has_value());
}

TEST_F(HeaderRulesTest, RefusesTwoContentLengthFieldsThatDisagree) {
    Fields fields = append(request_fields(), "content-length", "4");
    fields = append(fields, "content-length", "5");
    EXPECT_FALSE(parse_request_head(decode_all(fields)).has_value());
    Fields agreeing = append(request_fields(), "content-length", "4");
    agreeing = append(agreeing, "content-length", "4");
    EXPECT_TRUE(parse_request_head(decode_all(agreeing)).has_value());
}

TEST_F(HeaderRulesTest, RefusesAnUnknownPseudoHeader) {
    EXPECT_FALSE(
        parse_request_head(decode_all(append(request_fields(), ":status", "200"))).has_value());
}

// ---------------------------------------------------------------------------
// The same rules over a connection, where the verdict is a frame the peer reads.
// ---------------------------------------------------------------------------

class StreamRulesTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(reactor_.open().has_value());
        server_ = std::make_unique<Http2Server>(reactor_);
        server_->route("/echo/Echo", [](const GrpcRequest& request) {
            GrpcReply reply;
            reply.message = "echo:" + request.message;
            return reply;
        });
        server_->route("/echo/Large", [](const GrpcRequest&) {
            GrpcReply reply;
            reply.message = std::string(200U * 1024U, 'z');
            return reply;
        });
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

    DefaultReactor reactor_;
    std::unique_ptr<Http2Server> server_;
    std::thread loop_;
};

TEST_F(StreamRulesTest, RefusesAServerInitiatedStreamIdentifier) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    // Even identifiers belong to the server. A client that opens one is not confused about a
    // call, it is confused about which end of the connection it is.
    ASSERT_TRUE(client.send_headers(2, request_fields()));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
    EXPECT_EQ(server_->request_count(), 0U);
}

TEST_F(StreamRulesTest, RefusesAStreamIdentifierThatWentBackwards) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(5, request_fields()));
    // 5 is accepted and its reply is in flight; 3 is behind it.
    ASSERT_TRUE(client.send_headers(3, request_fields()));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
}

TEST_F(StreamRulesTest, RefusesASecondHeaderBlockOnTheSameStream) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(1, request_fields(), FLAG_END_STREAM));
    // A unary call carries no trailers, so this is not a request with a second block: it is a
    // stream identifier that did not increase.
    ASSERT_TRUE(client.send_headers(1, request_fields()));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
}

TEST_F(StreamRulesTest, RefusesDataOnAnIdleStream) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_data(7, grpc_body("nobody asked")));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
}

TEST_F(StreamRulesTest, ResetsAStreamThatKeepsSendingAfterItsEndStream) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(1, replace(request_fields(), ":path", "/echo/Large")));
    // A reply larger than the window keeps the stream alive on the server, which is what makes
    // the extra DATA land on a stream that exists but is closed for reading.
    ASSERT_TRUE(client.send_data(1, grpc_body("go"), FLAG_END_STREAM));
    ASSERT_TRUE(client.send_data(1, grpc_body("again")));
    const auto reset = require_frame(client, FrameType::RstStream,
                                     "a body after END_STREAM must end the stream, not be ignored");
    const auto code = parse_rst_stream(BufferView(reset.second));
    ASSERT_TRUE(code.has_value());
    EXPECT_EQ(code.value(), FrameError::StreamClosed);
}

TEST_F(StreamRulesTest, RefusesAHeaderListThatRepeatsAPseudoHeader) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(
        client.send_headers(1, append(request_fields(), ":path", "/echo/Other"), FLAG_END_STREAM));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
}

TEST_F(StreamRulesTest, RefusesAnUppercaseFieldNameOverTheWire) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(1, append(request_fields(), "X-Trace", "1"), FLAG_END_STREAM));
    const GoAway goaway = require_goaway(client);
    EXPECT_EQ(goaway.error, FrameError::Protocol);
}

// The two budgets are separate numbers, and this is the case that proves it: the declared
// message is above the message limit and below the stream limit, so only the message check can
// be what answered -- and it answers with a gRPC status rather than a reset, because the peer
// still has a connection worth using.
TEST_F(StreamRulesTest, RefusesAMessageAboveTheMessageLimitBeforeItsBodyArrives) {
    EXPECT_LT(tinyrpc::GRPC_MAX_MESSAGE_SIZE, tinyrpc::HTTP2_MAX_STREAM_BODY_SIZE);
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(1, request_fields()));

    const auto declared = static_cast<std::uint32_t>(tinyrpc::GRPC_MAX_MESSAGE_SIZE + 1U);
    std::string prefix(1, '\0');
    prefix.push_back(static_cast<char>((declared >> 24U) & 0xFFU));
    prefix.push_back(static_cast<char>((declared >> 16U) & 0xFFU));
    prefix.push_back(static_cast<char>((declared >> 8U) & 0xFFU));
    prefix.push_back(static_cast<char>(declared & 0xFFU));
    ASSERT_TRUE(client.send_data(1, prefix));

    const auto headers = require_frame(client, FrameType::Headers,
                                       "the refusal is a Trailers-Only reply, not a reset");
    EXPECT_TRUE(tinyrpc::http2::has_flag(headers.first, FLAG_END_STREAM));
    const Fields fields = client.decode_block(headers.second);
    std::string status;
    for (const auto& [name, value] : fields) {
        if (name == "grpc-status") {
            status = value;
        }
    }
    EXPECT_EQ(status, "8") << "8 is RESOURCE_EXHAUSTED, which is what a caller retries";
    EXPECT_EQ(server_->request_count(), 0U) << "the handler must never see the message";
}

TEST_F(StreamRulesTest, ResetsAStreamWhoseBodyExceedsTheStreamBudget) {
    RawClient client(port());
    ASSERT_TRUE(client.handshake());
    ASSERT_TRUE(client.send_headers(1, request_fields()));
    // The prefix declares a two byte message and the stream then keeps going: the message bound
    // is satisfied, so what has to stop this body is the stream's own budget. Sent in frame
    // sized chunks so the server reads them as DATA.
    std::string frames;
    append_frame(frames, FrameType::Data, 0, 1, tinyrpc::http2::encode_grpc_message("go"));
    const std::string chunk(tinyrpc::HTTP2_MAX_FRAME_SIZE, 'x');
    std::size_t sent = tinyrpc::http2::GRPC_PREFIX_SIZE + 2;
    while (sent <= tinyrpc::HTTP2_MAX_STREAM_BODY_SIZE) {
        append_frame(frames, FrameType::Data, 0, 1, chunk);
        sent += chunk.size();
    }
    ASSERT_TRUE(client.write_raw(frames));
    // The server answers every DATA with credit, so the reset arrives among those frames and
    // wait_for skips them; that is the real cost of this test.
    const auto reset = require_frame(client, FrameType::RstStream,
                                     "a body past the stream budget ends the stream");
    const auto code = parse_rst_stream(BufferView(reset.second));
    ASSERT_TRUE(code.has_value());
    EXPECT_EQ(code.value(), FrameError::EnhanceYourCalm);
    EXPECT_EQ(server_->request_count(), 0U);
}

}  // namespace
