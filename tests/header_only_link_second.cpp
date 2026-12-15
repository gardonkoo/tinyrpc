// The second unit of the header-only link check. It includes the same implementation
// headers as header_only_link_first.cpp and calls into that unit, which is the part a
// single translation unit cannot check.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/config/json.hpp"

namespace tinyrpc::test {

std::int64_t header_only_parse_number(std::string_view text);

std::size_t header_only_ini_section_count(std::string_view text);

TEST(HeaderOnlyLinkTest, ParsesThroughTheDefinitionOwnedByTheOtherUnit) {
    EXPECT_EQ(header_only_parse_number("42"), 42);
    EXPECT_EQ(header_only_parse_number("not json"), -1);
}

TEST(HeaderOnlyLinkTest, ReadsTheDocumentTheOtherUnitParsed) {
    EXPECT_EQ(header_only_ini_section_count("[a]\nk = v\n[b]\nk = v\n"), 2);
    EXPECT_EQ(header_only_ini_section_count("no sections here"), 0);
}

}  // namespace tinyrpc::test