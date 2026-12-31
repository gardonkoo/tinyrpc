#ifndef TINYRPC_SRC_TLS_TICKET_KEY_HPP
#define TINYRPC_SRC_TLS_TICKET_KEY_HPP

// The deployment-supplied ticket key both TLS backends read: one file, one key, one layout.
//
// A ticket key is the key the server wraps every session ticket in. Both libraries can generate
// one per process on their own, and a per-process key is why a ticket dies with the process that
// issued it -- across a restart, a deploy or a second instance behind a load balancer every peer
// is back to a full handshake. A file moves that key out of the process.
//
// Layout, 80 bytes written as one line of 160 hexadecimal characters:
//
//   [ name 16 bytes ][ AES-256 key 32 bytes ][ HMAC-SHA256 key 32 bytes ]
//
// The three fields are spelled out rather than left to a library's own struct because both
// backends read the same file: OpenSSL wants all three (AES-256-CBC for the ticket body,
// HMAC-SHA256 for its MAC, 16 bytes of key name in the ticket header), mbedTLS wants a cipher key
// and a key name (its first 4 bytes) and does its own authentication. The file is one key, not a
// pair: rotation is writing a new file -- the next tickets use it and the tickets wrapped in the
// old key fall back to a full handshake, which is the one predictable failure a rotation can
// have. Keeping an old key alive alongside the new one is a policy question this format does not
// try to answer.
//
// The format and its validation live in one header so the two backends cannot drift: a file
// accepted by one and refused by the other would make swapping `provider` change what starts.

#include <array>
#include <cstddef>
#include <fstream>
#include <string>
#include <string_view>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"

namespace tinyrpc::tls::detail {

inline constexpr std::size_t TICKET_KEY_NAME_BYTES = 16;
inline constexpr std::size_t TICKET_KEY_AES_BYTES = 32;
inline constexpr std::size_t TICKET_KEY_HMAC_BYTES = 32;
inline constexpr std::size_t TICKET_KEY_BYTES =
    TICKET_KEY_NAME_BYTES + TICKET_KEY_AES_BYTES + TICKET_KEY_HMAC_BYTES;
inline constexpr std::size_t TICKET_KEY_HEX_LENGTH = TICKET_KEY_BYTES * 2;

struct TicketKey {
    std::array<unsigned char, TICKET_KEY_NAME_BYTES> name{};
    std::array<unsigned char, TICKET_KEY_AES_BYTES> aes_key{};
    std::array<unsigned char, TICKET_KEY_HMAC_BYTES> hmac_key{};
};

inline int ticket_hex_digit(char character) {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

// Everything about the shape is checked here rather than left to an engine: a short line would
// fail later as an unexplained full handshake, while a named error at startup says what to fix.
// A file with more than one key line is refused as well -- the format has one key, and silently
// reading half of what the operator wrote would make the second half look effective when it is
// not.
inline Expected<TicketKey> read_ticket_key(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        TINYRPC_LOG_WARN("tls: cannot open ticket_key file %s", path.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }
    std::string text;
    if (!std::getline(file, text)) {
        TINYRPC_LOG_WARN("tls: ticket_key file %s is empty", path.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    if (text.size() != TICKET_KEY_HEX_LENGTH) {
        TINYRPC_LOG_WARN(
            "tls: ticket_key file %s holds %zu hex characters on its first line, expected %zu",
            path.c_str(), text.size(), TICKET_KEY_HEX_LENGTH);
        return ErrorCode::INVALID_ARGUMENT;
    }
    std::array<unsigned char, TICKET_KEY_BYTES> bytes{};
    for (std::size_t index = 0; index < TICKET_KEY_BYTES; ++index) {
        const int high = ticket_hex_digit(text[index * 2]);
        const int low = ticket_hex_digit(text[index * 2 + 1]);
        if (high < 0 || low < 0) {
            TINYRPC_LOG_WARN("tls: ticket_key file %s is not hexadecimal", path.c_str());
            return ErrorCode::INVALID_ARGUMENT;
        }
        bytes[index] = static_cast<unsigned char>((high << 4) | low);
    }
    std::string rest;
    while (std::getline(file, rest)) {
        for (char character : rest) {
            if (character != '\r' && character != ' ' && character != '\t') {
                TINYRPC_LOG_WARN(
                    "tls: ticket_key file %s holds more than one key line; it holds exactly one "
                    "80-byte key",
                    path.c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
        }
    }
    bool uniform = true;
    for (std::size_t index = 1; index < TICKET_KEY_BYTES; ++index) {
        if (bytes[index] != bytes[0]) {
            uniform = false;
            break;
        }
    }
    if (uniform) {
        TINYRPC_LOG_WARN(
            "tls: ticket_key file %s is a repeated byte; generate it from a random source "
            "(openssl rand -hex 80)",
            path.c_str());
        return ErrorCode::INVALID_ARGUMENT;
    }

    TicketKey key;
    for (std::size_t index = 0; index < TICKET_KEY_NAME_BYTES; ++index) {
        key.name[index] = bytes[index];
    }
    for (std::size_t index = 0; index < TICKET_KEY_AES_BYTES; ++index) {
        key.aes_key[index] = bytes[TICKET_KEY_NAME_BYTES + index];
    }
    for (std::size_t index = 0; index < TICKET_KEY_HMAC_BYTES; ++index) {
        key.hmac_key[index] = bytes[TICKET_KEY_NAME_BYTES + TICKET_KEY_AES_BYTES + index];
    }
    return key;
}

}  // namespace tinyrpc::tls::detail

#endif  // TINYRPC_SRC_TLS_TICKET_KEY_HPP
