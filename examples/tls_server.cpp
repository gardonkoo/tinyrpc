// The sample that turns the shipped server.ini into a listener and serves one request.
//
// Why this file exists: `examples/server.ini` has carried a `[tls]` section since `#146`, and
// until this program nothing in the tree read it. A sample no binary executes cannot fail,
// which is why the section could stay unwired while every unit test passed .Here the file is
// the input: parse it, assemble `[tls]`, serve, leave.
//
// A section this build cannot honour exits non-zero with the file and the reason *before* the
// listener is opened, so a refused start never leaves a port for the next process to trip over.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>

#include "tls_startup.hpp"

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/default_reactor.hpp"
#include "tinyrpc/net/tls/assembly.hpp"

namespace {

using tinyrpc::http::HttpMethod;
using tinyrpc::http::HttpRequest;
using tinyrpc::http::HttpResponse;

// How long the sample waits for the request it was built to serve. It bounds this program's
// own patience rather than a library resource, so it belongs here and not in constants.hpp:
// nothing in the library reads it.
constexpr std::chrono::seconds SERVE_BUDGET{30};

// How long an answer that is already being written may take before the loop is stopped. The
// request counter moves when the request is admitted, which is before the response is out, so
// stopping on the counter alone would cut the one answer this program promises to send.
constexpr std::chrono::milliseconds SHUTDOWN_GRACE{1000};

//`host:port`, the only key the samples parse by hand. There is no `[server]` parser in the
// library, and inventing one here would document a key no library code honours.
struct Endpoint {
    std::string host;
    std::uint16_t port = 0;
};

bool parse_endpoint(std::string_view listen, const std::string& path, Endpoint& endpoint) {
    const std::size_t colon = listen.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= listen.size()) {
        std::fprintf(stderr, "%s: [server] listen '%s' is not host:port\n", path.c_str(),
                     std::string(listen).c_str());
        return false;
    }
    std::uint32_t port = 0;
    for (const char character : listen.substr(colon + 1)) {
        if (character < '0' || character > '9') {
            std::fprintf(stderr, "%s: [server] listen '%s' has a non-numeric port\n", path.c_str(),
                         std::string(listen).c_str());
            return false;
        }
        port = port * 10U + static_cast<std::uint32_t>(character - '0');
        if (port > 65535U) {
            std::fprintf(stderr, "%s: [server] listen '%s' has a port outside 0..65535\n",
                         path.c_str(), std::string(listen).c_str());
            return false;
        }
    }
    endpoint.host.assign(listen.substr(0, colon));
    endpoint.port = static_cast<std::uint16_t>(port);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string path =
        argc > 1 ? std::string(argv[1]) : tinyrpc::examples::default_config_path("server.ini");

    auto startup = tinyrpc::examples::load_startup(path);
    if (!startup) {
        return 1;  // refused before a listener exists: nothing is bound
    }

    const auto listen = startup->document.get("server", "listen");
    if (!listen) {
        std::fprintf(stderr, "%s: [server] listen is missing\n", path.c_str());
        return 1;
    }
    Endpoint endpoint;
    if (!parse_endpoint(listen.value(), path, endpoint)) {
        return 1;
    }

    // The reactor creates its epoll/kqueue/… descriptors in open(), not in the constructor:
    // a reactor nobody opened refuses every timer, and the timing wheel the server arms in
    // prepare() is one -- so skipping this line would surface as "cannot listen" on a free
    // port, with the port's name in the message and the reactor's state the actual cause.
    tinyrpc::DefaultReactor reactor;
    const tinyrpc::Expected<void> opened = reactor.open();
    if (!opened) {
        const std::string_view why = tinyrpc::to_string(opened.error());
        std::fprintf(stderr, "%s: cannot open the reactor: %.*s\n", path.c_str(),
                     static_cast<int>(why.size()), why.data());
        return 1;
    }

    tinyrpc::http::HttpServer::Options options;
    // The line the whole sample exists for: the section that was just parsed is the record
    // layer this listener serves with. No factory, no context, no second source.
    options.tls = startup->assembly;

    tinyrpc::http::HttpServer server(reactor, options);
    const tinyrpc::Expected<void> routed =
        server.route(HttpMethod::GET, "/", [](const HttpRequest&) {
            HttpResponse response;
            response.content_type = "text/plain; charset=utf-8";
            response.body = "hello from the tinyrpc [tls] sample\n";
            return response;
        });
    if (!routed) {
        const std::string_view why = tinyrpc::to_string(routed.error());
        std::fprintf(stderr, "%s: cannot register GET /: %.*s\n", path.c_str(),
                     static_cast<int>(why.size()), why.data());
        return 1;
    }

    const tinyrpc::Expected<void> started = server.start(endpoint.host, endpoint.port);
    if (!started) {
        // Same reasoning as the [tls] refusal: the library's own sentence is queued.
        tinyrpc::log::logger().flush();
        const std::string_view why = tinyrpc::to_string(started.error());
        std::fprintf(stderr, "%s: cannot listen on %s:%u: %.*s\n", path.c_str(),
                     endpoint.host.c_str(), static_cast<unsigned>(endpoint.port),
                     static_cast<int>(why.size()), why.data());
        return 1;
    }
    std::fprintf(stdout, "tinyrpc sample listening on %s:%u, serving one request\n",
                 endpoint.host.c_str(), static_cast<unsigned>(server.port()));
    // A supervisor that redirects this stream waits for that line before it dials, so the line has
    // to leave the buffer while the process is still serving rather than when it exits: stdio
    // block-buffers a redirected stdout, and the wait would then last as long as the serve budget.
    std::fflush(stdout);

    // The loop runs on its own thread so this one can watch the counter and stop it from the
    // outside: `HttpServer::stop()` must not race the reactor dispatching the same connection.
    std::thread loop([&reactor] { (void)reactor.run(); });

    const auto deadline = std::chrono::steady_clock::now() + SERVE_BUDGET;
    while (server.request_count() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool served = server.request_count() > 0;
    if (served) {
        server.drain(SHUTDOWN_GRACE);
    }
    reactor.stop();
    loop.join();
    server.stop();

    if (!served) {
        std::fprintf(stderr, "%s: no request arrived within %llds\n", path.c_str(),
                     static_cast<long long>(SERVE_BUDGET.count()));
        return 1;
    }
    std::fprintf(stdout, "served %llu request(s), done\n",
                 static_cast<unsigned long long>(server.request_count()));
    // What this program logged while serving is part of its output; the queue is still draining
    // when main returns, so it is emptied here rather than left to a shutdown that does not
    // touch the logger.
    tinyrpc::log::logger().flush();
    return 0;
}
