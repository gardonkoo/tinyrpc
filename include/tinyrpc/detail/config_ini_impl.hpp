#ifndef TINYRPC_DETAIL_CONFIG_INI_IMPL_HPP
#define TINYRPC_DETAIL_CONFIG_INI_IMPL_HPP

// Bodies for tinyrpc/config/ini.hpp. Included by src/config/ini.cpp once when the
// core is compiled, and by the public header itself when TINYRPC_HEADER_ONLY is set:
// see tinyrpc/detail/core_inline.hpp for why the macro exists.

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/detail/core_inline.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::config {

#if defined(__APPLE__) && (!defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) || \
                           __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000)
namespace {

// libc++ before the macOS 26 SDK deletes the floating-point from_chars
// overload; keep the strtod fallback tied to that deployment target only.
inline Expected<double> parse_ini_double_fallback(std::string_view raw) {
    if (raw.empty()) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    const char first = raw.front();
    if (first == ' ' || first == '\t' || first == '\n' || first == '\r' || first == '\f' ||
        first == '\v' || first == '+') {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    if (raw.size() >= 2 && first == '0' && (raw[1] == 'x' || raw[1] == 'X')) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    const std::string text(raw);
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || end != text.c_str() + text.size()) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    if (errno == ERANGE) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    return value;
}

}  // namespace
#endif

// This file is a body, not a header with a body: in the header-only build the macro
// makes every definition inline, and in the compiled build exactly one translation
// unit (src/config/ini.cpp) includes it. The check cannot see the second fact from
// the file alone, so the verdict that these definitions could collide across units
// is switched off for the block. Everything else clang-tidy says about these lines
// still fails the build.
// NOLINTBEGIN(misc-definitions-in-headers)

TINYRPC_CORE_INLINE Expected<IniDocument> IniDocument::parse(std::string_view text) {
    if (text.size() > INI_MAX_FILE_SIZE) {
        TINYRPC_LOG_ERROR("ini document exceeds %zu bytes", INI_MAX_FILE_SIZE);
        return ErrorCode::LIMIT_EXCEEDED;
    }

    IniDocument document;
    std::string current_section;
    std::size_t line_number = 0;
    std::size_t offset = 0;
    while (offset <= text.size()) {
        const std::size_t end = text.find('\n', offset);
        const std::size_t length =
            end == std::string_view::npos ? text.size() - offset : end - offset;
        ++line_number;
        if (length > INI_MAX_LINE_LENGTH) {
            TINYRPC_LOG_ERROR("ini line %zu exceeds %zu bytes", line_number, INI_MAX_LINE_LENGTH);
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::string line(text.substr(offset, length));
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!document.consume_line(line, current_section)) {
            TINYRPC_LOG_ERROR("ini line %zu is malformed: %s", line_number, line.c_str());
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        if (end == std::string_view::npos) {
            break;
        }
        offset = end + 1;
    }
    return document;
}

TINYRPC_CORE_INLINE Expected<IniDocument> IniDocument::load_file(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        TINYRPC_LOG_ERROR("failed to open ini file: %s", path.c_str());
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    if (size < 0 || static_cast<std::uint64_t>(size) > INI_MAX_FILE_SIZE) {
        TINYRPC_LOG_ERROR("ini file %s exceeds %zu bytes", path.c_str(), INI_MAX_FILE_SIZE);
        return ErrorCode::LIMIT_EXCEEDED;
    }
    stream.seekg(0, std::ios::beg);
    std::string text(static_cast<std::size_t>(size), '\0');
    if (size > 0 && !stream.read(text.data(), size)) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    return parse(text);
}

TINYRPC_CORE_INLINE bool IniDocument::has_section(std::string_view section) const {
    return sections_.find(std::string(section)) != sections_.end();
}

TINYRPC_CORE_INLINE bool IniDocument::has_key(std::string_view section,
                                              std::string_view key) const {
    const auto section_it = sections_.find(std::string(section));
    return section_it != sections_.end() &&
           section_it->second.find(std::string(key)) != section_it->second.end();
}

TINYRPC_CORE_INLINE Expected<std::string_view> IniDocument::get(std::string_view section,
                                                                std::string_view key) const {
    const auto section_it = sections_.find(std::string(section));
    if (section_it == sections_.end()) {
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }
    const auto key_it = section_it->second.find(std::string(key));
    if (key_it == section_it->second.end()) {
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }
    return std::string_view(key_it->second);
}

TINYRPC_CORE_INLINE std::string IniDocument::get_or(std::string_view section, std::string_view key,
                                                    std::string fallback) const {
    const auto value = get(section, key);
    return value.has_value() ? std::string(value.value()) : std::move(fallback);
}

TINYRPC_CORE_INLINE Expected<std::int64_t> IniDocument::get_int(std::string_view section,
                                                                std::string_view key) const {
    const auto text = get(section, key);
    if (!text.has_value()) {
        return text.error();
    }
    const std::string_view raw = text.value();
    if (raw.empty()) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    std::int64_t value = 0;
    const char* first = raw.data();
    const char* last = raw.data() + raw.size();
    const auto [ptr, ec] = std::from_chars(first, last, value, 10);
    if (ec == std::errc::result_out_of_range) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (ec != std::errc() || ptr != last) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    return value;
}

TINYRPC_CORE_INLINE Expected<double> IniDocument::get_double(std::string_view section,
                                                             std::string_view key) const {
    const auto text = get(section, key);
    if (!text.has_value()) {
        return text.error();
    }
    const std::string_view raw = text.value();
    if (raw.empty()) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
#if defined(__APPLE__) && (!defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) || \
                           __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000)
    return parse_ini_double_fallback(raw);
#else
    double value = 0.0;
    const char* first = raw.data();
    const char* last = raw.data() + raw.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec == std::errc::result_out_of_range) {
        return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
    }
    if (ec != std::errc() || ptr != last) {
        return ErrorCode::CONFIG_PARSE_ERROR;
    }
    return value;
#endif
}

TINYRPC_CORE_INLINE Expected<bool> IniDocument::get_bool(std::string_view section,
                                                         std::string_view key) const {
    const auto text = get(section, key);
    if (!text.has_value()) {
        return text.error();
    }
    const std::string lowered = lower_ascii(text.value());
    if (lowered == "true" || lowered == "1" || lowered == "yes" || lowered == "on") {
        return true;
    }
    if (lowered == "false" || lowered == "0" || lowered == "no" || lowered == "off") {
        return false;
    }
    return ErrorCode::CONFIG_PARSE_ERROR;
}

TINYRPC_CORE_INLINE std::vector<std::string> IniDocument::section_names() const {
    std::vector<std::string> names;
    names.reserve(sections_.size());
    for (const auto& [fst, snd] : sections_) {
        names.push_back(fst);
    }
    return names;
}

TINYRPC_CORE_INLINE std::size_t IniDocument::key_count(std::string_view section) const {
    const auto section_it = sections_.find(std::string(section));
    return section_it == sections_.end() ? 0 : section_it->second.size();
}

TINYRPC_CORE_INLINE std::vector<std::string> IniDocument::key_names(
    std::string_view section) const {
    std::vector<std::string> names;
    const auto section_it = sections_.find(std::string(section));
    if (section_it == sections_.end()) {
        return names;
    }
    names.reserve(section_it->second.size());
    for (const auto& [fst, snd] : section_it->second) {
        names.push_back(fst);
    }
    return names;
}

TINYRPC_CORE_INLINE std::string_view IniDocument::trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return text.substr(begin, end - begin);
}

TINYRPC_CORE_INLINE std::string IniDocument::lower_ascii(std::string_view text) {
    std::string lowered(text);
    for (char& character : lowered) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return lowered;
}

TINYRPC_CORE_INLINE bool IniDocument::is_valid_name(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    for (const char character : name) {
        const unsigned char value = static_cast<unsigned char>(character);
        if (std::isalnum(value) == 0 && character != '_' && character != '.' && character != '-') {
            return false;
        }
    }
    return true;
}

TINYRPC_CORE_INLINE bool IniDocument::consume_line(std::string_view line,
                                                   std::string& current_section) {
    const std::string_view trimmed = trim(line);
    if (trimmed.empty() || trimmed.front() == ';' || trimmed.front() == '#') {
        return true;
    }
    if (trimmed.front() == '[') {
        if (trimmed.back() != ']' || trimmed.size() < 3) {
            return false;
        }
        const std::string_view name = trim(trimmed.substr(1, trimmed.size() - 2));
        if (!is_valid_name(name) || name.size() > INI_MAX_KEY_LENGTH) {
            return false;
        }
        if (sections_.find(std::string(name)) == sections_.end() &&
            sections_.size() >= INI_MAX_SECTION_COUNT) {
            TINYRPC_LOG_ERROR("ini document exceeds %zu sections", INI_MAX_SECTION_COUNT);
            return false;
        }
        current_section.assign(name);
        sections_.try_emplace(current_section);
        return true;
    }

    const std::size_t separator = trimmed.find('=');
    if (separator == std::string_view::npos) {
        return false;
    }
    const std::string_view key = trim(trimmed.substr(0, separator));
    const std::string_view value = trim(trimmed.substr(separator + 1));
    if (!is_valid_name(key) || key.size() > INI_MAX_KEY_LENGTH ||
        value.size() > INI_MAX_VALUE_LENGTH) {
        return false;
    }
    if (current_section.empty()) {
        return false;
    }

    auto& entries = sections_[current_section];
    if (entries.find(std::string(key)) == entries.end() &&
        entries.size() >= INI_MAX_KEY_COUNT_PER_SECTION) {
        TINYRPC_LOG_ERROR("ini section %s exceeds %zu keys", current_section.c_str(),
                          INI_MAX_KEY_COUNT_PER_SECTION);
        return false;
    }
    const auto inserted = entries.insert_or_assign(std::string(key), std::string(value));
    if (!inserted.second) {
        TINYRPC_LOG_WARN("ini key %s.%s overridden by a later value", current_section.c_str(),
                         std::string(key).c_str());
    }
    return true;
}

// NOLINTEND(misc-definitions-in-headers)
}  // namespace tinyrpc::config

#endif  // TINYRPC_DETAIL_CONFIG_INI_IMPL_HPP