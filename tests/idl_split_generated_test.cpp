#include "echo_split.idl.hpp"

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using demo::split::Meta;
using demo::split::SplitRequest;
using demo::split::SplitResponse;
using demo::split::State;
using tinyrpc::Buffer;

// The generated test binary reads the schema the way idlc built it: the root document plus
// the file it imports, so a type declared in the other file has to arrive intact.
void load_idl(tinyrpc::idl::Schema& schema) {
    const auto parsed = tinyrpc::idl::parse_idl_file(TINYRPC_TEST_SPLIT_IDL_PATH, schema);
    ASSERT_TRUE(parsed.has_value()) << tinyrpc::to_string(parsed.error());
}

TEST(IdlcSplitIdlTest, ImportsAndRetiredTagsReachTheSchema) {
    tinyrpc::idl::Schema schema;
    const auto parsed = tinyrpc::idl::parse_idl_file(TINYRPC_TEST_SPLIT_IDL_PATH, schema);
    ASSERT_TRUE(parsed.has_value()) << tinyrpc::to_string(parsed.error());

    // Both documents land in one schema, and the imported one comes first.
    ASSERT_EQ(schema.message_count(), 3U);
    ASSERT_EQ(schema.enum_count(), 1U);
    EXPECT_EQ(schema.message_at(0)->name, "Meta");
    EXPECT_EQ(schema.message_at(1)->name, "SplitRequest");
    EXPECT_EQ(schema.message_at(2)->name, "SplitResponse");
    EXPECT_EQ(schema.package(), "demo.split");

    const tinyrpc::idl::MessageDescriptor* request = schema.find_message("SplitRequest");
    ASSERT_NE(request, nullptr);
    EXPECT_TRUE(request->is_reserved_number(4U));
    EXPECT_TRUE(request->is_reserved_number(7U));
    EXPECT_FALSE(request->is_reserved_number(5U));
    EXPECT_TRUE(request->is_reserved_name("legacy_text"));
    EXPECT_FALSE(request->is_reserved_name("text"));

    // A field whose type came from the import still resolves to the imported descriptor.
    ASSERT_EQ(request->field_count, 3U);
    ASSERT_NE(request->fields[1].message_type, nullptr);
    EXPECT_EQ(request->fields[1].message_type->name, "Meta");
    ASSERT_NE(request->fields[2].enum_type, nullptr);
    EXPECT_EQ(request->fields[2].enum_type->name, "State");
}

TEST(IdlcSplitIdlTest, RoundTripsTypesFromBothFiles) {
    tinyrpc::idl::Schema schema;
    load_idl(schema);
    ASSERT_NE(SplitRequest::descriptor(schema), nullptr);
    ASSERT_NE(Meta::descriptor(schema), nullptr);

    SplitRequest request;
    request.text = "split";
    request.meta.emplace();
    request.meta->trace_id = "trace-9";
    request.meta->created_at = 1700000001;
    request.state = State::RUNNING;

    Buffer encoded;
    const auto encoded_result = demo::split::encode(request, schema, encoded);
    ASSERT_TRUE(encoded_result.has_value()) << tinyrpc::to_string(encoded_result.error());

    SplitRequest decoded;
    const auto decoded_result = demo::split::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value()) << tinyrpc::to_string(decoded_result.error());
    EXPECT_EQ(decoded.text, "split");
    EXPECT_EQ(decoded.state, State::RUNNING);
    if (const auto& meta = decoded.meta) {
        EXPECT_EQ(meta->trace_id, "trace-9");
        EXPECT_EQ(meta->created_at, 1700000001);
    } else {
        ADD_FAILURE() << "meta is missing";
    }
}

TEST(IdlcSplitIdlTest, RepeatedImportedMessagesKeepTheirOrder) {
    tinyrpc::idl::Schema schema;
    load_idl(schema);

    SplitResponse response;
    response.text = "pong";
    for (int index = 0; index < 3; ++index) {
        Meta meta;
        meta.created_at = index;
        response.history.push_back(meta);
    }

    Buffer encoded;
    ASSERT_TRUE(demo::split::encode(response, schema, encoded).has_value());

    SplitResponse decoded;
    const auto decoded_result = demo::split::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value()) << tinyrpc::to_string(decoded_result.error());
    ASSERT_EQ(decoded.history.size(), 3U);
    EXPECT_EQ(decoded.history[2].created_at, 2);
}

}  // namespace