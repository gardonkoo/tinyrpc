// The second unit of the header-only link check. It includes the same implementation
// headers as header_only_link_first.cpp and calls into that unit, which is the part a
// single translation unit cannot check.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"

namespace tinyrpc::test {

std::int64_t header_only_parse_number(std::string_view text);

std::size_t header_only_ini_section_count(std::string_view text);

std::size_t header_only_idl_message_count(std::string_view text);

std::size_t header_only_resolved_path_size(std::string_view importer, std::string_view request);

TEST(HeaderOnlyLinkTest, ParsesThroughTheDefinitionOwnedByTheOtherUnit) {
    EXPECT_EQ(header_only_parse_number("42"), 42);
    EXPECT_EQ(header_only_parse_number("not json"), -1);
}

TEST(HeaderOnlyLinkTest, ReadsTheDocumentTheOtherUnitParsed) {
    EXPECT_EQ(header_only_ini_section_count("[a]\nk = v\n[b]\nk = v\n"), 2);
    EXPECT_EQ(header_only_ini_section_count("no sections here"), 0);
}

TEST(HeaderOnlyLinkTest, ParsesIdlThroughTheDefinitionOwnedByTheOtherUnit) {
    EXPECT_EQ(header_only_idl_message_count("message A { optional int32 x = 1; }"), 1);
    EXPECT_EQ(header_only_idl_message_count("not an idl document"), 0);
    EXPECT_EQ(header_only_resolved_path_size("/a/root.idl", "../b.idl"), 6);
}

TEST(HeaderOnlyLinkTest, UsesTheLoaderDefinitionInThisUnit) {
    idl::Schema schema;
    const auto parsed = idl::parse_idl_file("/definitely/not/here.idl", schema);
    EXPECT_FALSE(parsed.has_value());

    idl::Schema inline_schema;
    const auto inline_parsed = idl::parse_idl("message B { optional int32 y = 1; }", inline_schema);
    EXPECT_TRUE(inline_parsed.has_value());
    EXPECT_EQ(inline_schema.message_count(), 1U);
}

}  // namespace tinyrpc::test