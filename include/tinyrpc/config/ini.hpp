#ifndef TINYRPC_CONFIG_INI_HPP
#define TINYRPC_CONFIG_INI_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/expected.hpp"

namespace tinyrpc::config {

// Static startup configuration in a deliberately small INI dialect:
//   [section]
//   key = value
//   ; comment
//
// Blank lines and comments are skipped, whitespace around sections, keys and
// values is trimmed, and a repeated key overwrites the earlier value with a
// warning. Nested sections and multi-line values are not supported.
//
// The bodies live in detail/config_ini_impl.hpp.
class IniDocument {
public:
    static Expected<IniDocument> parse(std::string_view text);

    static Expected<IniDocument> load_file(const std::string& path);

    bool has_section(std::string_view section) const;

    bool has_key(std::string_view section, std::string_view key) const;

    Expected<std::string_view> get(std::string_view section, std::string_view key) const;

    std::string get_or(std::string_view section, std::string_view key, std::string fallback) const;

    Expected<std::int64_t> get_int(std::string_view section, std::string_view key) const;

    // A decimal floating point value, for the handful of settings that are a ratio rather
    // than a count (the sampling share is the one in this library). Parsed strictly
    // with the same error split as get_int: junk is a parse error, a value the double
    // cannot hold is out of range. A non-finite spelling such as `inf` or `nan` parses
    // successfully here because it is a valid double; rejecting it belongs to the
    // component that knows the number is a share.
    Expected<double> get_double(std::string_view section, std::string_view key) const;

    Expected<bool> get_bool(std::string_view section, std::string_view key) const;

    std::size_t section_count() const noexcept { return sections_.size(); }

    std::vector<std::string> section_names() const;

    std::size_t key_count(std::string_view section) const;

    // Every key of a section, in the document's own order. A component that validates its
    // section against a schema needs the names to report the key it did not understand, and
    // "ignore what I do not know" is exactly the behaviour such a component is replacing.
    // An absent section has no keys and is not an error, the way `has_section` reports it.
    std::vector<std::string> key_names(std::string_view section) const;

private:
    static std::string_view trim(std::string_view text);

    static std::string lower_ascii(std::string_view text);

    static bool is_valid_name(std::string_view name);

    // Returns false only for lines that must fail the whole document.
    bool consume_line(std::string_view line, std::string& current_section);

    std::map<std::string, std::map<std::string, std::string>> sections_;
};

}  // namespace tinyrpc::config

#if defined(TINYRPC_HEADER_ONLY)
#include "tinyrpc/detail/config_ini_impl.hpp"
#endif

#endif  // TINYRPC_CONFIG_INI_HPP