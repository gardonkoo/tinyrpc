#include <cstddef>
#include <cstdint>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

extern "C" int tinyrpc_fuzz_one_input(const std::uint8_t* data, std::size_t size) {
    if (size > tinyrpc::IDL_MAX_SOURCE_SIZE) {
        return 0;
    }
    const std::string_view source(reinterpret_cast<const char*>(data), size);
    tinyrpc::idl::Schema schema;
    (void)tinyrpc::idl::parse_idl(source, schema);
    return 0;
}
