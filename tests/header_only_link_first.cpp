// The first of the two units that make the header-only path a gate.
//
// Both units include the implementation headers, and this one owns the definitions the
// other calls, so linking them into one executable proves two things at once: the mode's
// definitions can be included twice without colliding, and the two units really are one
// binary rather than two self-contained ones. tests/CMakeLists.txt says why a single unit
// would not be enough.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"
#include "tinyrpc/rpc/rpc_channel.hpp"
#include "tinyrpc/rpc/rpc_client.hpp"
#include "tinyrpc/rpc/rpc_server.hpp"

namespace tinyrpc::test {

std::int64_t header_only_parse_number(std::string_view text) {
    const auto value = config::JsonParser::parse(text);
    if (!value.has_value()) {
        return -1;
    }
    const auto number = value.value().as_int();
    return number.has_value() ? number.value() : -1;
}

std::size_t header_only_ini_section_count(std::string_view text) {
    const auto document = config::IniDocument::parse(text);
    return document.has_value() ? document.value().section_count() : 0;
}

std::size_t header_only_idl_message_count(std::string_view text) {
    idl::Schema schema;
    const auto parsed = idl::parse_idl(text, schema);
    return parsed.has_value() ? schema.message_count() : 0;
}

std::size_t header_only_resolved_path_size(std::string_view importer, std::string_view request) {
    return idl::resolve_import_path(importer, request).size();
}

}  // namespace tinyrpc::test