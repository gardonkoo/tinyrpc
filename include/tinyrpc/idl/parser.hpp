#ifndef TINYRPC_IDL_PARSER_HPP
#define TINYRPC_IDL_PARSER_HPP

#include <functional>
#include <string>
#include <string_view>

#include "tinyrpc/expected.hpp"

namespace tinyrpc::idl {

class Schema;

// Resolves one `import "path";` directive into the text of that document.
//
// The parser never touches the file system: `request` is the path as written, `importing` is
// the resolved path of the document holding the directive, and `resolved_path` is what the
// loader decided to read. The cycle check and the read-once check both key on that decision,
// so two spellings of one file have to resolve to one string.
using ImportLoader = std::function<Expected<std::string>(
    std::string_view request, std::string_view importing, std::string& resolved_path)>;

// Parses one IDL document into schema. An `import` directive has nowhere to resolve without
// a loader, so a document that carries one fails with IDL_IMPORT_FAILED here; the overload
// below, or `parse_idl_file` in `tinyrpc/idl/loader.hpp`, reads a tree of files.
Expected<void> parse_idl(std::string_view source, Schema& schema);

// Parses `source` and everything it imports. `origin` names this document for the cycle check
// and is what the loader sees as the importing path.
Expected<void> parse_idl(std::string_view source, std::string_view origin,
                         const ImportLoader& loader, Schema& schema);

}  // namespace tinyrpc::idl

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/idl_parser_impl.hpp"
#endif

#endif  // TINYRPC_IDL_PARSER_HPP
