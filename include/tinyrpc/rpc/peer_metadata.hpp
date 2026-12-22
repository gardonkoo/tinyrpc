#ifndef TINYRPC_RPC_PEER_METADATA_HPP
#define TINYRPC_RPC_PEER_METADATA_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/http2/internal/headers.hpp"

namespace tinyrpc::rpc {

namespace internal {

// A header name in the lower case the wire requires. Callers may hand over either case; the
// fold happens once, when the entry is taken, so a lookup never allocates.
inline std::string fold_header_name(std::string_view name) {
    std::string folded;
    folded.reserve(name.size());
    for (const char character : name) {
        folded.push_back(character >= 'A' && character <= 'Z'
                             ? static_cast<char>(character - 'A' + 'a')
                             : character);
    }
    return folded;
}

// Whether the query name, in any case, is the folded one it is compared with.
inline bool equals_folded(std::string_view folded, std::string_view name) noexcept {
    if (folded.size() != name.size()) {
        return false;
    }
    for (std::size_t index = 0; index < folded.size(); ++index) {
        const char queried = name[index] >= 'A' && name[index] <= 'Z'
                                 ? static_cast<char>(name[index] - 'A' + 'a')
                                 : name[index];
        if (folded[index] != queried) {
            return false;
        }
    }
    return true;
}

// The fields that are not the caller's to say, in either direction. `folded` is a name that
// has already been through fold_header_name.
//
// Four groups, for four different reasons. The pseudo headers belong to HTTP/2 itself and a
// regular field may not carry one. The connection specific fields are the ones RFC 9113 says
// a request carrying them is malformed, so nothing here should ever see one and a header that
// claims to be one is not passed on. `grpc-*` is the protocol's own: encoding, timeout,
// status, message and every `-bin` are read, answered or refused by the endpoint, and a copy
// of `grpc-timeout` in a handler's view would be a number that no longer decides anything.
// The last group is what this library has already taken for itself -- the two credential
// headers have been read into the call's metadata, and content-type / content-length / te /
// host describe the framing rather than the call.
inline bool reserved_header(std::string_view folded) noexcept {
    if (::tinyrpc::http2::internal::is_pseudo_header(folded) ||
        ::tinyrpc::http2::internal::is_connection_specific(folded) ||
        folded.rfind("grpc-", 0) == 0) {
        return true;
    }
    return folded == "content-type" || folded == "content-length" || folded == "te" ||
           folded == "host" || folded == "authorization" || folded == "x-tinyrpc-token";
}

// Whether one more entry fits the count and byte budgets both directions use. The byte count
// is names plus values, which is what the memory is actually spent on; the value limit is
// separate because one oversized value is the case that a per-entry cap exists for.
inline bool header_fits(std::size_t entries, std::size_t bytes, std::string_view folded,
                        std::string_view value, std::size_t max_entries,
                        std::size_t max_bytes) noexcept {
    return entries < max_entries && value.size() <= GRPC_METADATA_MAX_VALUE_LENGTH &&
           bytes + folded.size() + value.size() <= max_bytes;
}

}  // namespace internal

// What the caller's own headers say, for the transports that carry any.
//
// This is deliberately not codec::FrameMetadata. That struct is the RPC metadata block: a tag
// plus fixed length fields, laid out on the wire and decoded by every link and every language
// binding of this protocol. HTTP/2 request headers are a transport fact -- they exist only
// while a gRPC call is being carried, a native caller has none, and a general map there would
// be a change to a shared wire contract made to solve a local problem. So they travel beside
// the call rather than inside the frame.
//
// Everything here came from a peer that may send whatever it likes, so the list is bounded
// and filtered as it is taken: at most GRPC_METADATA_MAX_ENTRIES entries and
// GRPC_METADATA_MAX_BYTES of names and values, an entry longer than
// GRPC_METADATA_MAX_VALUE_LENGTH is dropped rather than cropped (a truncated tracing id is a
// wrong tracing id, and a handler cannot tell it apart from a real one), and the fields in
// internal::reserved_header are not part of it at all.
class PeerMetadata {
public:
    PeerMetadata() = default;

    // Keeps the header if it says something the call does not already know, and answers
    // whether it did. Repeated names are all kept: a gRPC caller is allowed to send the same
    // metadata key more than once, and merging them would be this layer answering a question
    // the handler is better placed to answer.
    bool add(std::string_view name, std::string_view value) {
        const std::string folded = internal::fold_header_name(name);
        if (folded.size() > GRPC_METADATA_MAX_NAME_LENGTH ||
            !::tinyrpc::http2::internal::is_valid_field_name(folded) ||
            internal::reserved_header(folded) ||
            !::tinyrpc::http2::internal::is_valid_field_value(value)) {
            return false;
        }
        if (!internal::header_fits(entries_.size(), bytes_, folded, value,
                                   GRPC_METADATA_MAX_ENTRIES, GRPC_METADATA_MAX_BYTES)) {
            return false;
        }
        bytes_ += folded.size() + value.size();
        entries_.emplace_back(folded, std::string(value));
        return true;
    }

    bool empty() const noexcept { return entries_.empty(); }

    std::size_t size() const noexcept { return entries_.size(); }

    // What the entries cost, so a caller can see how much of the budget a peer spent.
    std::size_t bytes() const noexcept { return bytes_; }

    // The first value sent under this name, or an empty view when it was not sent. The first
    // rather than the last because that is the one a gateway in front of us would forward, and
    // a handler that needs every copy reads entries().
    std::string_view get(std::string_view name) const noexcept {
        for (const auto& entry : entries_) {
            if (internal::equals_folded(entry.first, name)) {
                return entry.second;
            }
        }
        return {};
    }

    bool contains(std::string_view name) const noexcept { return !get(name).empty(); }

    // In the order the peer sent them, names already folded.
    const std::vector<std::pair<std::string, std::string>>& entries() const noexcept {
        return entries_;
    }

    // The view an accessor answers with when the call had no headers of its own. A single
    // empty instance rather than a null pointer, so a link or a handler that reads a header
    // does not have to test for the transport it is being called over.
    static const PeerMetadata& none() noexcept {
        static const PeerMetadata empty_instance;
        return empty_instance;
    }

private:
    std::vector<std::pair<std::string, std::string>> entries_;
    std::size_t bytes_ = 0;
};

// What the call wants to say back, in headers of its own: a request id it echoed, which shard
// answered, a retry counter. Written by a link or by the handler, rendered by whichever
// transport has a header block to put it in.
//
// Bounded the same way as the request side, with a smaller budget, because the peer did not
// ask for these: a reply that spends kilobytes on headers is a reply whose body arrived late.
// A refused entry is a false answer rather than an exception, and the call itself is never
// withheld for it.
class ReplyMetadata {
public:
    ReplyMetadata() = default;

    // Sets a name, replacing an earlier value for the same name. False means the entry was
    // refused -- reserved, malformed, or past the budget -- and in that case an earlier value
    // for that name is left as it was, because half an update reads worse than the old answer.
    bool set(std::string_view name, std::string_view value) {
        const std::string folded = internal::fold_header_name(name);
        if (folded.size() > GRPC_METADATA_MAX_NAME_LENGTH ||
            !::tinyrpc::http2::internal::is_valid_field_name(folded) ||
            internal::reserved_header(folded) ||
            !::tinyrpc::http2::internal::is_valid_field_value(value) ||
            value.size() > GRPC_METADATA_MAX_VALUE_LENGTH) {
            return false;
        }
        for (auto& entry : entries_) {
            if (entry.first != folded) {
                continue;
            }
            const std::size_t grown = bytes_ - entry.second.size() + value.size();
            if (grown > GRPC_REPLY_METADATA_MAX_BYTES) {
                return false;
            }
            bytes_ = grown;
            entry.second.assign(value);
            return true;
        }
        if (!internal::header_fits(entries_.size(), bytes_, folded, value,
                                   GRPC_REPLY_METADATA_MAX_ENTRIES,
                                   GRPC_REPLY_METADATA_MAX_BYTES)) {
            return false;
        }
        bytes_ += folded.size() + value.size();
        entries_.emplace_back(folded, std::string(value));
        return true;
    }

    // Drops everything, for a caller that reuses one instance across attempts.
    void clear() noexcept {
        entries_.clear();
        bytes_ = 0;
    }

    bool empty() const noexcept { return entries_.empty(); }

    std::size_t size() const noexcept { return entries_.size(); }

    std::size_t bytes() const noexcept { return bytes_; }

    const std::vector<std::pair<std::string, std::string>>& entries() const noexcept {
        return entries_;
    }

private:
    std::vector<std::pair<std::string, std::string>> entries_;
    std::size_t bytes_ = 0;
};

// The header channel of one call, both directions, grouped so a caller that has neither says
// nothing extra: `invoke_unary(service, method, request)` stays exactly what it was. `peer` is
// what arrived, read only for the call; `reply` is where the call leaves what should travel
// back. A transport without a header block passes both as null, which is the native frame
// path and the reason every use of either is guarded.
struct CallHeaders {
    const PeerMetadata* peer = nullptr;
    ReplyMetadata* reply = nullptr;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_PEER_METADATA_HPP
