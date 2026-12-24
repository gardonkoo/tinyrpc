#ifndef TINYRPC_HTTP_INTERNAL_CONTENT_CODING_HPP
#define TINYRPC_HTTP_INTERNAL_CONTENT_CODING_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "tinyrpc/compress/internal/estimator.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::http::internal {

// Which content coding one HTTP response should carry, decided from the request's
// `Accept-Encoding` and from the bytes about to be written.
//
// The negotiation is a pure function of a header value and a buffer, deliberately, because
// three layers ask the same question with different answers available: the HTTP/1 server
// knows only the compressor its operator configured, the HTTP/2 server knows the same, and
// the client has to answer the mirror question about a response it just received. One
// implementation here is what keeps "what the caller asked for" from meaning three
// slightly different things in three files.
//
// The three answers are not three degrees of success:
//
//   * an absent `Accept-Encoding` is identity, never an error. A caller that predates this
//     header keeps working byte for byte, which is the property that lets an old client
//     talk to a new server and a new client to an old server;
//   * a coding the caller asked for and this endpoint can produce is chosen only when the
//     body is worth it: below the size floor, or already entropy coded, the answer is
//     identity rather than a compressor call that would grow the message;
//   * a caller that refuses identity and asks only for codings this endpoint cannot produce
//     gets NOT_ACCEPTABLE, because answering in a coding it said it cannot read produces the
//     one response it is guaranteed to reject.
//
// `q=0` is a refusal and not a weak preference, which is the distinction the naive parser
// gets wrong: `gzip;q=0` means this endpoint must not send gzip, while `gzip` alone means it
// may. The estimates follow RFC 9110 12.5.3: identity is acceptable unless a more specific
// entry or the wildcard says otherwise, and the wildcard governs the codings the caller did
// not name.
//
// Every name in the returned structures points into the string that was parsed. The caller
// owns that header value and keeps it alive for as long as it uses the result, which is
// always the request it came from: copying the names would be a per request allocation for
// a handful of bytes that outlive the decision anyway.

struct CodingPreference {
    std::string_view name;
    // The `q` value of this entry. One when the caller wrote no parameter at all.
    double quality = 1.0;
};

// One parsed `Accept-Encoding` field, in the order the caller's preferences apply.
struct AcceptEncoding {
    // Highest quality first; ties keep the order the caller wrote them, because two codings
    // the caller rated equally are a caller who does not care which one wins.
    std::vector<CodingPreference> codings;
    bool wildcard = false;
    double wildcard_quality = 0.0;

    // The quality that applies to `coding`, wildcard and identity defaulting included.
    // Zero means this endpoint must not send that coding.
    double quality_of(std::string_view coding) const noexcept {
        for (const CodingPreference& preference : codings) {
            if (HttpRequest::equals_ignore_case(preference.name, coding)) {
                return preference.quality;
            }
        }
        if (wildcard) {
            return wildcard_quality;
        }
        // Nothing named this coding and no wildcard covered it. Identity is the exception:
        // a message without a content coding is what every caller can read by default.
        return HttpRequest::equals_ignore_case(coding, "identity") ? 1.0 : 0.0;
    }
};

// Parses one `qvalue`: `0`, `1`, `0.5` and `1.000` are the shapes the grammar allows.
inline bool parse_qvalue(std::string_view text, double& quality) noexcept {
    if (text.empty() || (text[0] != '0' && text[0] != '1')) {
        return false;
    }
    const bool is_one = text[0] == '1';
    std::size_t index = 1;
    double fraction = 0.0;
    if (index < text.size()) {
        if (text[index] != '.') {
            return false;
        }
        ++index;
        // A trailing dot with no digits is legal: the grammar's digit run is 0*3DIGIT.
        double scale = 0.1;
        std::size_t digits = 0;
        while (index < text.size()) {
            const char digit = text[index];
            if (digit < '0' || digit > '9' || digits >= 3) {
                return false;
            }
            // `1.5` is not a quality; only zeros may follow a leading one.
            if (is_one && digit != '0') {
                return false;
            }
            fraction += static_cast<double>(digit - '0') * scale;
            scale /= 10.0;
            ++digits;
            ++index;
        }
    }
    quality = is_one ? 1.0 : fraction;
    return true;
}

// The quality named by the parameters of one coding, `;q=...` being the one that matters.
// A malformed value is treated as if no parameter had been written, which keeps a broken
// header from disabling compression on every response.
inline double parse_quality_parameters(std::string_view parameters) noexcept {
    std::size_t cursor = 0;
    while (cursor < parameters.size()) {
        const std::size_t semicolon = parameters.find(';', cursor);
        const std::string_view parameter = trim(parameters.substr(
            cursor,
            semicolon == std::string_view::npos ? parameters.size() - cursor : semicolon - cursor));
        cursor = semicolon == std::string_view::npos ? parameters.size() : semicolon + 1;
        if (parameter.size() >= 2 && (parameter[0] == 'q' || parameter[0] == 'Q') &&
            parameter[1] == '=') {
            double quality = 1.0;
            if (parse_qvalue(trim(parameter.substr(2)), quality)) {
                return quality;
            }
            return 1.0;
        }
    }
    return 1.0;
}

inline AcceptEncoding parse_accept_encoding(std::string_view value) {
    AcceptEncoding result;
    std::size_t cursor = 0;
    while (cursor < value.size()) {
        const std::size_t comma = value.find(',', cursor);
        const std::string_view element = trim(value.substr(
            cursor, comma == std::string_view::npos ? value.size() - cursor : comma - cursor));
        cursor = comma == std::string_view::npos ? value.size() : comma + 1;
        if (element.empty()) {
            continue;
        }
        std::string_view name = element;
        double quality = 1.0;
        const std::size_t semicolon = element.find(';');
        if (semicolon != std::string_view::npos) {
            name = trim(element.substr(0, semicolon));
            quality = parse_quality_parameters(element.substr(semicolon + 1));
        }
        // A name that is not a token is how one header line tries to be two; the whole
        // element is dropped rather than guessed at.
        if (!is_http_token(name)) {
            continue;
        }
        if (name == "*") {
            result.wildcard = true;
            result.wildcard_quality = quality;
            continue;
        }
        result.codings.push_back(CodingPreference{name, quality});
    }
    std::stable_sort(result.codings.begin(), result.codings.end(),
                     [](const CodingPreference& left, const CodingPreference& right) {
                         return left.quality > right.quality;
                     });
    return result;
}

// The codings one `Content-Encoding` field names, in the order they were applied. A response
// naming more than one is a coding stack this endpoint cannot undo in one call, which is why
// the caller gets the list rather than the first token.
inline std::vector<std::string_view> parse_content_encoding(std::string_view value) {
    std::vector<std::string_view> codings;
    std::size_t cursor = 0;
    while (cursor < value.size()) {
        const std::size_t comma = value.find(',', cursor);
        const std::string_view coding = trim(value.substr(
            cursor, comma == std::string_view::npos ? value.size() - cursor : comma - cursor));
        cursor = comma == std::string_view::npos ? value.size() : comma + 1;
        if (coding.empty()) {
            continue;
        }
        codings.push_back(coding);
    }
    return codings;
}

// The `Accept-Encoding` a client sends: this build's codings in its own preference order.
// Empty input produces an empty string, which is exactly what a client that can undo nothing
// should advertise.
inline std::string format_accept_encoding(const std::vector<std::string_view>& codings) {
    std::string value;
    for (const std::string_view coding : codings) {
        if (coding.empty()) {
            continue;
        }
        if (!value.empty()) {
            value.append(", ");
        }
        value.append(coding);
    }
    return value;
}

enum class CodingKind : std::uint8_t {
    IDENTITY,        // send the bytes as they are
    COMPRESS,        // run `coding` over the body and name it in `Content-Encoding`
    NOT_ACCEPTABLE,  // nothing this endpoint can produce satisfies the caller; answer 406
};

struct CodingDecision {
    CodingKind kind = CodingKind::IDENTITY;
    // The coding to apply. Meaningful only when `kind` is COMPRESS, and it points into the
    // `supported` list the caller passed in.
    std::string_view coding{};
};

// Decides one response. `supported` is what this endpoint can produce, in the order it
// prefers when the caller rated two codings equally; `min_body_size` is the floor below
// which a compressor call is never worth the framing it adds.
inline CodingDecision choose_content_coding(const AcceptEncoding& accept,
                                            const std::vector<std::string_view>& supported,
                                            BufferView body, std::size_t min_body_size) noexcept {
    std::string_view best{};
    double best_quality = 0.0;
    for (const std::string_view coding : supported) {
        const double quality = accept.quality_of(coding);
        if (quality <= 0.0) {
            continue;
        }
        if (best.empty() || quality > best_quality) {
            best = coding;
            best_quality = quality;
        }
    }
    if (best.empty()) {
        if (accept.quality_of("identity") > 0.0) {
            return CodingDecision{};
        }
        return CodingDecision{CodingKind::NOT_ACCEPTABLE, std::string_view{}};
    }
    // The caller will take `best`, but only if the bytes make the framing worth it. Sending
    // identity is always allowed once the caller has not refused it, and the caller that
    // rated `best` above identity still reads the answer.
    if (accept.quality_of("identity") > 0.0) {
        if (body.size() < min_body_size || !compress::internal::worth_compressing(body)) {
            return CodingDecision{};
        }
    }
    return CodingDecision{CodingKind::COMPRESS, best};
}

}  // namespace tinyrpc::http::internal

#endif  // TINYRPC_HTTP_INTERNAL_CONTENT_CODING_HPP
