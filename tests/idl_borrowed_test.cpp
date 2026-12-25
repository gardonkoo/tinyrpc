#include "borrowed.idl.hpp"
#include "borrowed.idl.server.hpp"

#include <fstream>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using demo::borrowed::BorrowedRequest;
using tinyrpc::Buffer;
using tinyrpc::Expected;

// Tests read an engaged optional through this instead of dereferencing it: a gtest ASSERT_*
// does not teach clang-tidy that the member is engaged, and the bare dereference is what the
// unchecked-optional check is right to flag.
template <typename T>
T value_of(const std::optional<T>& value) {
    if (!value.has_value()) {
        ADD_FAILURE() << "expected a value";
        return T{};
    }
    return *value;
}

// What a borrowed field is shows up in the generated type, so a handler that keeps one cannot
// pretend it owns the bytes.
static_assert(std::is_same_v<decltype(BorrowedRequest::note), std::optional<std::string_view>>,
              "a borrowed string field must decode into a view");
static_assert(std::is_same_v<decltype(BorrowedRequest::blob), std::optional<std::string_view>>,
              "a borrowed bytes field must decode into a view");
static_assert(std::is_same_v<decltype(BorrowedRequest::text), std::string>,
              "an unannotated string field must stay an owning string");

class BorrowedServiceImpl : public demo::borrowed::BorrowedService {
public:
    Expected<BorrowedRequest> Echo(const BorrowedRequest& request) override {
        BorrowedRequest response;
        response.text = request.text;
        response.note = request.note;
        response.blob = request.blob;
        response.count = request.count;
        return response;
    }

    Expected<demo::borrowed::OwnedRequest> EchoOwned(
        const demo::borrowed::OwnedRequest& request) override {
        demo::borrowed::OwnedRequest response;
        response.text = request.text;
        response.note = request.note;
        response.blob = request.blob;
        response.count = request.count;
        return response;
    }
};

std::string load_idl() {
    std::ifstream stream(TINYRPC_TEST_BORROWED_IDL_PATH, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

TEST(IdlcBorrowedTest, RoundTripsTypedStructsThroughViews) {
    tinyrpc::idl::Schema schema;
    const auto parsed = tinyrpc::idl::parse_idl(load_idl(), schema);
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));

    BorrowedRequest request;
    request.text = "hello";
    request.note = std::string_view("note-bytes");
    request.blob = std::string_view("\x00\x01\x02", 3);
    request.count = 7;

    Buffer encoded;
    const auto encoded_result = demo::borrowed::encode(request, schema, encoded);
    ASSERT_TRUE(encoded_result.has_value())
        << std::string(tinyrpc::to_string(encoded_result.error()));

    BorrowedRequest decoded;
    const auto decoded_result = demo::borrowed::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value())
        << std::string(tinyrpc::to_string(decoded_result.error()));

    EXPECT_EQ(decoded.text, "hello");
    EXPECT_EQ(value_of(decoded.note), "note-bytes");
    EXPECT_EQ(value_of(decoded.blob), std::string_view("\x00\x01\x02", 3));
    EXPECT_EQ(decoded.count, 7);

    // Writing a borrowed field back out produces the bytes it names, so a decoded request can
    // be forwarded without materialising it first.
    Buffer again;
    ASSERT_TRUE(demo::borrowed::encode(decoded, schema, again).has_value());
    EXPECT_EQ(again.size(), encoded.size());
    EXPECT_EQ(again.view().as_string_view(), encoded.view().as_string_view());
}

TEST(IdlcBorrowedTest, AnswersThroughTheInPlaceDispatcher) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    BorrowedServiceImpl service;
    demo::borrowed::BorrowedServiceDispatcher dispatcher(service, schema);

    BorrowedRequest request;
    request.text = "ping";
    request.note = std::string_view("borrowed-note");
    request.count = 3;

    Buffer payload;
    ASSERT_TRUE(demo::borrowed::encode(request, schema, payload).has_value());

    Buffer out;
    ASSERT_TRUE(dispatcher.dispatch_into("Echo", payload.view(), out).has_value());

    BorrowedRequest response;
    ASSERT_TRUE(demo::borrowed::decode(out.view(), schema, response).has_value());
    EXPECT_EQ(response.text, "ping");
    EXPECT_EQ(value_of(response.note), "borrowed-note");
    EXPECT_EQ(response.count, 3);
    EXPECT_FALSE(response.blob.has_value());
}

// A borrowed value names the request buffer itself. The next case relies on that: if the view
// had been a copy, nothing below would break when the buffer is reused.
TEST(IdlcBorrowedTest, BorrowsFromTheRequestBufferAndNotACopy) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    BorrowedRequest request;
    request.text = "ping";
    request.note = std::string_view("borrowed-note");

    Buffer payload;
    ASSERT_TRUE(demo::borrowed::encode(request, schema, payload).has_value());

    BorrowedRequest decoded;
    ASSERT_TRUE(demo::borrowed::decode(payload.view(), schema, decoded).has_value());
    const std::string_view borrowed = value_of(decoded.note);
    EXPECT_EQ(borrowed, "borrowed-note");

    const auto* begin = payload.view().data();
    const auto* end = begin + payload.view().size();
    const auto* note = reinterpret_cast<const std::uint8_t*>(borrowed.data());
    EXPECT_GE(note, begin);
    EXPECT_LE(note + borrowed.size(), end);
}

TEST(IdlcBorrowedTest, KeepsTheReplyIndependentOfTheRequestBuffer) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    BorrowedServiceImpl service;
    demo::borrowed::BorrowedServiceDispatcher dispatcher(service, schema);

    BorrowedRequest request;
    request.text = "ping";
    request.note = std::string_view("borrowed-note");

    Buffer payload;
    ASSERT_TRUE(demo::borrowed::encode(request, schema, payload).has_value());

    Buffer out;
    ASSERT_TRUE(dispatcher.dispatch_into("Echo", payload.view(), out).has_value());

    // The caller takes its buffer back and writes something else into it: the reply has to
    // still say what the handler answered, because the answer was encoded before this point.
    payload.clear();
    const std::string overwrite("xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    payload.append(tinyrpc::BufferView{std::string_view(overwrite)});

    BorrowedRequest response;
    ASSERT_TRUE(demo::borrowed::decode(out.view(), schema, response).has_value());
    EXPECT_EQ(response.text, "ping");
    EXPECT_EQ(value_of(response.note), "borrowed-note");
}

TEST(IdlcBorrowedTest, KeepsAnUnannotatedFieldWhenTheRequestBufferIsGone) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    BorrowedRequest request;
    request.text = "owned-text";

    Buffer payload;
    ASSERT_TRUE(demo::borrowed::encode(request, schema, payload).has_value());

    BorrowedRequest decoded;
    ASSERT_TRUE(demo::borrowed::decode(payload.view(), schema, decoded).has_value());
    payload.clear();
    const std::string overwrite("yyyyyyyyyyyyyyyyyyyyyyyyyyyyyy");
    payload.append(tinyrpc::BufferView{std::string_view(overwrite)});

    // No option, no view: this member owns its bytes and survives whatever the buffer does.
    EXPECT_EQ(decoded.text, "owned-text");
}

}  // namespace
