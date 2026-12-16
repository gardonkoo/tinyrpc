#ifndef TINYRPC_IDL_LOADER_HPP
#define TINYRPC_IDL_LOADER_HPP

#include <string>
#include <string_view>

#include "tinyrpc/expected.hpp"

namespace tinyrpc::idl {

class Schema;

// Joins `request` onto the directory of `importer` and normalises `.` and `..` segments, so two
// spellings of one file end up as one string. The cycle check and the read-once check in the
// parser both key on that string, which is the only reason this has to be exact.
std::string resolve_import_path(std::string_view importer, std::string_view request);

// Reads one document, bounded by IDL_MAX_SOURCE_SIZE. A missing or oversized file is an error
// rather than an empty document: an empty document parses, and would silently drop every
// symbol the file that imported it expected to find.
Expected<std::string> read_idl_file(std::string_view path);

// Parses `path` and everything it imports, resolving each directive relative to the file that
// issued it. Idempotent in the usual sense: the same tree always produces the same schema, and
// a document reached by two paths is read once.
Expected<void> parse_idl_file(std::string_view path, Schema& schema);

}  // namespace tinyrpc::idl

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/idl_loader_impl.hpp"
#endif

#endif  // TINYRPC_IDL_LOADER_HPP
