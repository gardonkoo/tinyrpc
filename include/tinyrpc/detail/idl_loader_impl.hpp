#ifndef TINYRPC_DETAIL_IDL_LOADER_IMPL_HPP
#define TINYRPC_DETAIL_IDL_LOADER_IMPL_HPP

// Bodies for tinyrpc/idl/loader.hpp. Included by src/idl/loader.cpp once when the
// core is compiled, and by the public header itself when TINYRPC_HEADER_ONLY is set:
// see tinyrpc/detail/core_inline.hpp for why the macro exists.

#include <cstddef>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/loader.hpp"
#include "tinyrpc/idl/parser.hpp"
#include "tinyrpc/idl/schema.hpp"

namespace tinyrpc::idl {

// This file is a body, not a header with a body: in the header-only build the macro
// makes every definition inline, and in the compiled build exactly one translation
// unit (src/idl/loader.cpp) includes it.
// NOLINTBEGIN(misc-definitions-in-headers)

// Joins `request` onto the directory of `importer` and normalises `.` and `..` segments, so two
// spellings of one file end up as one string. The cycle check and the read-once check in the
// parser both key on that string, which is the only reason this has to be exact.
TINYRPC_CORE_INLINE std::string resolve_import_path(std::string_view importer,
                                                    std::string_view request) {
    // An absolute request stands alone; a relative one is joined onto the importing file's
    // directory and inherits its leading slash. Without that second half, "/a/b/root.idl" +
    // "base.idl" normalises to a path relative to nowhere.
    const bool request_absolute = !request.empty() && request.front() == '/';
    const bool rooted = request_absolute || (!importer.empty() && importer.front() == '/');
    std::string combined;
    if (request_absolute) {
        combined.assign(request);
    } else {
        const std::size_t separator = importer.find_last_of("/\\");
        if (separator != std::string_view::npos) {
            combined.assign(importer.substr(0, separator + 1));
        }
        combined.append(request);
    }

    std::string normalized;
    std::size_t offset = 0;
    while (offset < combined.size()) {
        const std::size_t next = combined.find_first_of("/\\", offset);
        const std::size_t end = next == std::string::npos ? combined.size() : next;
        const std::string_view segment(combined.data() + offset, end - offset);
        if (segment.empty() || segment == ".") {
            // A leading slash, a doubled slash or an explicit "." adds nothing.
        } else if (segment == "..") {
            const std::size_t slash = normalized.find_last_of('/');
            normalized.erase(slash == std::string::npos ? 0 : slash);
        } else {
            if (!normalized.empty()) {
                normalized.push_back('/');
            }
            normalized.append(segment);
        }
        if (next == std::string::npos) {
            break;
        }
        offset = next + 1;
    }
    if (rooted) {
        normalized.insert(normalized.begin(), '/');
    }
    return normalized;
}

// True when `candidate` is `root` itself or sits below it, compared segment by segment so a root
// of "/a/b" does not also claim "/a/bc". Both strings come from resolve_import_path above, so
// they already use one separator and carry no "." or "..". A root of nothing (a bare file name
// entry, or ".") means the current directory, where every relative path is below and no absolute
// one is - and absolute requests are refused before this is asked.
TINYRPC_CORE_INLINE bool path_is_within(std::string_view root,
                                        std::string_view candidate) noexcept {
    while (!root.empty() && root.back() == '/') {
        root.remove_suffix(1);
    }
    if (root.empty() || root == ".") {
        return !candidate.empty() && candidate.front() != '/';
    }
    if (candidate.size() <= root.size()) {
        return candidate == root;
    }
    return candidate.compare(0, root.size(), root) == 0 && candidate[root.size()] == '/';
}

// The join above, plus the boundary: an import may not start at the filesystem root and may not
// land outside `root`. The join alone re-roots whatever it is given, which is how
// "../../../../etc/passwd" used to come out as "/etc/passwd".
TINYRPC_CORE_INLINE Expected<std::string> resolve_import_path_within(std::string_view importer,
                                                                     std::string_view request,
                                                                     std::string_view root) {
    if (request.empty() || request.front() == '/' || request.front() == '\\') {
        return ErrorCode::IDL_IMPORT_FAILED;
    }
    const std::string normalized_root = resolve_import_path(std::string_view{}, root);
    std::string resolved = resolve_import_path(importer, request);
    if (resolved.empty() || !path_is_within(normalized_root, resolved)) {
        return ErrorCode::IDL_IMPORT_FAILED;
    }
    return resolved;
}

// Reads one document, bounded by IDL_MAX_SOURCE_SIZE. A missing or oversized file is an error
// rather than an empty document: an empty document parses, and would silently drop every
// symbol the file that imported it expected to find.
TINYRPC_CORE_INLINE Expected<std::string> read_idl_file(std::string_view path) {
    std::ifstream stream(std::string(path), std::ios::binary);
    if (!stream) {
        return ErrorCode::IDL_IMPORT_FAILED;
    }
    std::string content;
    char chunk[4096];
    while (stream.good()) {
        stream.read(chunk, static_cast<std::streamsize>(sizeof(chunk)));
        const std::streamsize got = stream.gcount();
        if (got <= 0) {
            break;
        }
        if (content.size() + static_cast<std::size_t>(got) > IDL_MAX_SOURCE_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        content.append(chunk, static_cast<std::size_t>(got));
    }
    return content;
}

// Parses `path` and everything it imports, resolving each directive relative to the file that
// issued it. Idempotent in the usual sense: the same tree always produces the same schema, and
// a document reached by two paths is read once.
TINYRPC_CORE_INLINE Expected<void> parse_idl_file(std::string_view path, Schema& schema,
                                                  const LoaderOptions& options) {
    const Expected<std::string> source = read_idl_file(path);
    if (!source) {
        schema.clear();
        return source.error();
    }
    // The default root is the directory of the entry file, so a document may split itself up
    // without the caller stating anything. A tree wider than one directory passes its own root.
    const std::string root = options.import_root.empty()
                                 ? resolve_import_path(path, std::string_view{})
                                 : resolve_import_path(std::string_view{}, options.import_root);
    const std::string origin(path);
    const ImportLoader loader = [root](std::string_view request, std::string_view importing,
                                       std::string& resolved) -> Expected<std::string> {
        const Expected<std::string> confined = resolve_import_path_within(importing, request, root);
        if (!confined) {
            return confined.error();
        }
        resolved = confined.value();
        return read_idl_file(resolved);
    };
    return parse_idl(source.value(), origin, loader, schema);
}

TINYRPC_CORE_INLINE Expected<void> parse_idl_file(std::string_view path, Schema& schema) {
    return parse_idl_file(path, schema, LoaderOptions{});
}
// NOLINTEND(misc-definitions-in-headers)

}  // namespace tinyrpc::idl

#endif  // TINYRPC_DETAIL_IDL_LOADER_IMPL_HPP
