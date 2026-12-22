#ifndef TINYRPC_HTTP_INTERNAL_CSRF_GUARD_HPP
#define TINYRPC_HTTP_INTERNAL_CSRF_GUARD_HPP

#include <cstddef>
#include <string_view>

#include "tinyrpc/constants.hpp"

namespace tinyrpc::http::internal {

// What a request looks like to a guard whose whole job is telling a script from a page.
enum class CsrfVerdict {
    // Either not a mutation, or a mutation that provably did not come from a browser.
    clean,
    // A content type a form can produce without a preflight: the shape of a cross-site post.
    simple_form,
    // The request says where it came from, and that is not where it arrived.
    cross_origin,
    // A browser is in the path -- the request carries an Origin -- and it has not proved it can
    // set a header, which a cross-site page cannot do without a preflight this plane never answers.
    missing_header,
};

struct CsrfRequest {
    std::string_view method;
    // Empty when the request carried no Content-Type at all, which a form cannot do: browsers
    // always label the three form encodings.
    std::string_view content_type;
    // Empty when the request carried no Origin, which browsers send on every mutating request
    // and non-browser clients almost never send.
    std::string_view origin;
    std::string_view host;
    bool csrf_header = false;
};

// The CSRF rules, as a function over the request's headers rather than over a socket.
//
// The plane authenticates with a bearer token and no cookie, so a cross-site request has nothing
// to ride on today: this is defence in depth for the deployment that puts a cookie-authenticating
// proxy in front of it, and for the browser that reaches the port through that proxy. The three
// rules are the three things a form cannot do:
//
//   1. It cannot choose a content type outside the three form encodings, so those are refused on
//      a mutation -- and this rule holds without an Origin, which is what makes it the backstop
//      for a browser or proxy that strips the header.
//   2. It cannot forge an Origin that disagrees with the Host it is talking to, so a disagreement
//      is refused.
//   3. It cannot set a custom header without a preflight, so a request that shows browser
//      evidence -- an Origin -- must also carry the header.
//
// A request with no Origin and no form content type is a script, a supervisor or an operator's
// curl, and none of the three rules has anything to say about it. That is why the plane's own
// clients and its probes keep working unchanged.
class CsrfGuard {
public:
    // A mutation is anything that is not a read: GET, HEAD and OPTIONS are the three verbs that
    // are defined not to change state, and everything else -- including the ones this plane does
    // not route -- is treated as a mutation, so a route added later inherits the guard rather than
    // having to remember it.
    static bool mutating(std::string_view method) noexcept {
        return !(equals_ignore_case(method, "GET") || equals_ignore_case(method, "HEAD") ||
                 equals_ignore_case(method, "OPTIONS"));
    }

    static CsrfVerdict inspect(const CsrfRequest& request) noexcept {
        if (!mutating(request.method)) {
            return CsrfVerdict::clean;
        }
        if (simple_form_content_type(request.content_type)) {
            return CsrfVerdict::simple_form;
        }
        if (request.origin.empty()) {
            return CsrfVerdict::clean;
        }
        if (!same_origin(request.origin, request.host)) {
            return CsrfVerdict::cross_origin;
        }
        if (!request.csrf_header) {
            return CsrfVerdict::missing_header;
        }
        return CsrfVerdict::clean;
    }

    // The name the answer and the audit line use, so a client that is refused learns what to add
    // from the refusal rather than from the documentation.
    static std::string_view header_name() noexcept { return ADMIN_CSRF_HEADER; }

    static std::string_view reason(CsrfVerdict verdict) noexcept {
        switch (verdict) {
            case CsrfVerdict::simple_form:
                return "form content type refused on a mutation";
            case CsrfVerdict::cross_origin:
                return "Origin does not match Host";
            case CsrfVerdict::missing_header:
                return "browser request without the csrf header";
            case CsrfVerdict::clean:
                break;
        }
        return "";
    }

private:
    static bool equals_ignore_case(std::string_view lhs, std::string_view rhs) noexcept {
        if (lhs.size() != rhs.size()) {
            return false;
        }
        for (std::size_t index = 0; index < lhs.size(); ++index) {
            if (lower(lhs[index]) != lower(rhs[index])) {
                return false;
            }
        }
        return true;
    }

    static char lower(char value) noexcept {
        return (value >= 'A' && value <= 'Z') ? static_cast<char>(value - 'A' + 'a') : value;
    }

    // The mediatype, without its parameters, against the three encodings a form can submit. All
    // three are refused because a browser can post them cross-site with no preflight, and the
    // plane has no form routes: every mutating route reads JSON.
    static bool simple_form_content_type(std::string_view content_type) noexcept {
        const std::size_t semicolon = content_type.find(';');
        std::string_view media = content_type.substr(0, semicolon);
        while (!media.empty() && (media.back() == ' ' || media.back() == '\t')) {
            media.remove_suffix(1);
        }
        while (!media.empty() && (media.front() == ' ' || media.front() == '\t')) {
            media.remove_prefix(1);
        }
        return equals_ignore_case(media, "text/plain") ||
               equals_ignore_case(media, "application/x-www-form-urlencoded") ||
               equals_ignore_case(media, "multipart/form-data");
    }

    // `host[:port]`, with the IPv6 literal kept in its brackets. A port is whatever follows the
    // last colon outside brackets.
    static void split_authority(std::string_view authority, std::string_view& host,
                                std::string_view& port) noexcept {
        if (!authority.empty() && authority.front() == '[') {
            const std::size_t close = authority.find(']');
            if (close == std::string_view::npos) {
                host = authority;
                port = {};
                return;
            }
            host = authority.substr(0, close + 1);
            const std::string_view rest = authority.substr(close + 1);
            if (!rest.empty() && rest.front() == ':') {
                port = rest.substr(1);
            }
            return;
        }
        const std::size_t colon = authority.rfind(':');
        if (colon == std::string_view::npos) {
            host = authority;
            port = {};
            return;
        }
        host = authority.substr(0, colon);
        port = authority.substr(colon + 1);
    }

    // The port an origin's scheme implies when it names none, and nothing for a scheme this
    // table does not know: an unknown scheme leaves the comparison to the explicit port rather
    // than guessing.
    static std::string_view default_port(std::string_view scheme) noexcept {
        if (equals_ignore_case(scheme, "http") || equals_ignore_case(scheme, "ws")) {
            return "80";
        }
        if (equals_ignore_case(scheme, "https") || equals_ignore_case(scheme, "wss")) {
            return "443";
        }
        return {};
    }

    // Whether the Origin the request names is the authority it arrived at. The scheme is not
    // compared with anything the request carries -- the plane does not know whether it is behind
    // a TLS terminator -- but it decides what an absent port on either side means, so
    // `https://host` and `Host: host` agree, and so do `https://host:8443` and `Host: host:8443`.
    //
    // An opaque origin is a refusal rather than a pass: `Origin: null` names a sandboxed frame or
    // a file, which is exactly the case this guard exists for and cannot be verified.
    static bool same_origin(std::string_view origin, std::string_view host) noexcept {
        const std::size_t scheme_end = origin.find("://");
        if (scheme_end == std::string_view::npos) {
            return false;
        }
        const std::string_view scheme = origin.substr(0, scheme_end);
        std::string_view authority = origin.substr(scheme_end + 3);
        const std::size_t slash = authority.find('/');
        if (slash != std::string_view::npos) {
            authority = authority.substr(0, slash);
        }
        if (authority.empty()) {
            return false;
        }
        std::string_view origin_host;
        std::string_view origin_port;
        split_authority(authority, origin_host, origin_port);
        std::string_view host_host;
        std::string_view host_port;
        split_authority(host, host_host, host_port);
        if (host_host.empty() || !equals_ignore_case(origin_host, host_host)) {
            return false;
        }
        // A Host with no port is on the scheme's default; a deployment whose plane is not is one
        // whose Host header names the port, because every client that is not on the default
        // sends it.
        const std::string_view implied = default_port(scheme);
        const std::string_view want = origin_port.empty() ? implied : origin_port;
        const std::string_view got = host_port.empty() ? implied : host_port;
        if (want.empty() || got.empty()) {
            // Unknown scheme, so no default to reason from: the two must say the same thing.
            return origin_port == host_port;
        }
        return want == got;
    }
};

}  // namespace tinyrpc::http::internal

#endif  // TINYRPC_HTTP_INTERNAL_CSRF_GUARD_HPP
