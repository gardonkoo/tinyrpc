// The sample that turns the shipped client.ini into one request and prints the answer.
//
// Why this file exists: the sibling `tls_server.cpp` proves the `[tls]` section reaches a
// listener; this one proves it reaches a *dial*. Both read the same file through the same
// `load_startup()`, so the pair shows the two ends of one configuration rather than two
// programs that happen to share a header.
//
// The protocol is printed as what this program actually spoke. `HttpClient` is the HTTP/1.1
// client; the HTTP/2 client is another type built from another assembly (SNI and ALPN are
// baked into a context, so one `[tls]` section serves one peer name and one protocol
// preference). A line promising "h1 or h2" would therefore be a promise this binary cannot
// keep, which is the failure mode these samples exist to remove.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "tls_startup.hpp"

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_client.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/tls/assembly.hpp"

namespace {

// The one endpoint this sample dials, read from `[client]` -- the section the file already
// carried for the pool and channel settings, so there is no second address to drift from.
struct Target {
    std::string host;
    std::uint16_t port = 0;
};

}  // namespace

int main(int argc, char** argv) {
    const std::string path =
        argc > 1 ? std::string(argv[1]) : tinyrpc::examples::default_config_path("client.ini");

    auto startup = tinyrpc::examples::load_startup(path);
    if (!startup) {
        return 1;  // refused before anything was dialled
    }

    const auto host = startup->document.get("client", "host");
    if (!host) {
        std::fprintf(stderr, "%s: [client] host is missing\n", path.c_str());
        return 1;
    }
    const auto port = startup->document.get_int("client", "port");
    if (!port || port.value() <= 0 || port.value() > 65535) {
        std::fprintf(stderr, "%s: [client] port is missing or outside 1..65535\n", path.c_str());
        return 1;
    }

    Target target;
    target.host.assign(host.value());
    target.port = static_cast<std::uint16_t>(port.value());

    tinyrpc::http::HttpClient client(target.host, target.port);
    // The line the whole sample exists for: the section that was just parsed is the record
    // layer this dial uses. No context, no factory, no second source.
    client.set_tls(startup->assembly);

    const auto started = std::chrono::steady_clock::now();
    const auto response = client.get("/");
    if (!response) {
        tinyrpc::log::logger().flush();
        const std::string_view why = tinyrpc::to_string(response.error());
        std::fprintf(stderr, "%s: GET http://%s:%u/ failed: %.*s\n", path.c_str(),
                     target.host.c_str(), static_cast<unsigned>(target.port),
                     static_cast<int>(why.size()), why.data());
        return 1;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();

    const tinyrpc::http::HttpResponseMessage& answer = response.value();
    std::fprintf(stdout, "GET http://%s:%u/ -> HTTP/1.1 %d %s in %lld us (%s)\n",
                 target.host.c_str(), static_cast<unsigned>(target.port), answer.status,
                 answer.reason_phrase.c_str(), static_cast<long long>(elapsed),
                 startup->assembly.describe().c_str());
    if (!answer.body.empty()) {
        std::fwrite(answer.body.data(), 1, answer.body.size(), stdout);
        if (answer.body.back() != '\n') {
            std::fputc('\n', stdout);
        }
    }

    // The record layer logs what it negotiated; a caller reading this program's output wants
    // that line with it, and the queue is still draining when main returns.
    tinyrpc::log::logger().flush();
    return answer.status >= 200 && answer.status < 300 ? 0 : 1;
}
