#include "map_oneof.idl.client.hpp"
#include "map_oneof.idl.hpp"
#include "map_oneof.idl.server.hpp"

#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/util/buffer.hpp"

namespace {

using demo::features::EntryMeta;
using demo::features::FeatureRecord;
using tinyrpc::Buffer;
using tinyrpc::ErrorCode;
using tinyrpc::Expected;

class FeatureServiceImpl : public demo::features::FeatureService {
public:
    Expected<FeatureRecord> Store(const FeatureRecord& request) override { return request; }
};

std::string load_idl() {
    std::ifstream stream(TINYRPC_TEST_FEATURES_IDL_PATH, std::ios::binary);
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

TEST(IdlcFeaturesGeneratedTest, RoundTripsMapsAndOneof) {
    tinyrpc::idl::Schema schema;
    const auto parsed = tinyrpc::idl::parse_idl(load_idl(), schema);
    ASSERT_TRUE(parsed.has_value()) << std::string(tinyrpc::to_string(parsed.error()));

    FeatureRecord record;
    record.string_counts = {{"alpha", 1}, {"beta", 2}};
    record.names_by_id = {{7, "seven"}};
    EntryMeta meta;
    meta.label = "first-meta";
    record.metas = {{"first", meta}};
    record.name = "hello";

    Buffer encoded;
    const auto encoded_result = demo::features::encode(record, schema, encoded);
    ASSERT_TRUE(encoded_result.has_value())
        << std::string(tinyrpc::to_string(encoded_result.error()));

    FeatureRecord decoded;
    const auto decoded_result = demo::features::decode(encoded.view(), schema, decoded);
    ASSERT_TRUE(decoded_result.has_value())
        << std::string(tinyrpc::to_string(decoded_result.error()));

    ASSERT_EQ(decoded.string_counts.size(), 2U);
    EXPECT_EQ(decoded.string_counts["alpha"], 1);
    EXPECT_EQ(decoded.string_counts["beta"], 2);

    ASSERT_EQ(decoded.names_by_id.size(), 1U);
    EXPECT_EQ(decoded.names_by_id[7], "seven");

    ASSERT_EQ(decoded.metas.size(), 1U);
    EXPECT_EQ(decoded.metas.at("first").label, "first-meta");

    ASSERT_TRUE(decoded.name.has_value());
    EXPECT_EQ(*decoded.name, "hello");
    EXPECT_FALSE(decoded.id.has_value());
    EXPECT_FALSE(decoded.meta.has_value());
}

TEST(IdlcFeaturesGeneratedTest, ClientCallsServerDispatcher) {
    tinyrpc::idl::Schema schema;
    ASSERT_TRUE(tinyrpc::idl::parse_idl(load_idl(), schema).has_value());

    FeatureServiceImpl service;
    demo::features::FeatureServiceDispatcher dispatcher(service, schema);
    demo::features::FeatureServiceClient client(
        [&dispatcher](std::string_view service_name, std::string_view method,
                      tinyrpc::BufferView request) {
            EXPECT_EQ(service_name, demo::features::FeatureServiceClient::service_name());
            return dispatcher.dispatch(method, request);
        },
        schema);

    FeatureRecord request;
    request.names_by_id = {{9, "nine"}};
    request.id = 42;

    const auto response = client.Store(request);
    ASSERT_TRUE(response.has_value()) << std::string(tinyrpc::to_string(response.error()));
    ASSERT_TRUE(response->id.has_value());
    EXPECT_EQ(*response->id, 42);
    EXPECT_FALSE(response->name.has_value());
    ASSERT_EQ(response->names_by_id.size(), 1U);
    EXPECT_EQ(response->names_by_id.at(9), "nine");
}

}  // namespace
