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

// Resolves one import inside `root` and refuses it when it leaves: a request that starts at the
// filesystem root, or one whose resolved path is not below `root`. `resolve_import_path` above is
// the plain joiner and confines nothing; this is the boundary the loader enforces, so a document
// cannot name a file the application never meant to hand it.
Expected<std::string> resolve_import_path_within(std::string_view importer,
                                                 std::string_view request, std::string_view root);

// Where the loader may read from. `import_root` bounds every import the tree resolves: an import
// that lands outside it is refused rather than opened. Empty means the directory of the entry
// file, which is enough for one document that splits itself up and is the least an application
// can grant. The entry file itself is read as given - it is the caller's own path, not a path the
// document chose.
struct LoaderOptions {
    std::string import_root;
};

// Parses `path` and everything it imports, resolving each directive relative to the file that
// issued it. Idempotent in the usual sense: the same tree always produces the same schema, and
// a document reached by two paths is read once. Imports are confined to the root above; pass a
// root wider than one directory when the tree is wider, and accept that a document in the tree
// can then read every file below that root.
Expected<void> parse_idl_file(std::string_view path, Schema& schema, const LoaderOptions& options);

// The same with the default confinement: the directory of `path`.
Expected<void> parse_idl_file(std::string_view path, Schema& schema);

}  // namespace tinyrpc::idl

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/idl_loader_impl.hpp"
#endif

#endif  // TINYRPC_IDL_LOADER_HPP
