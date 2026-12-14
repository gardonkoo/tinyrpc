#ifndef TINYRPC_HTTP_ADMIN_SERVER_HPP
#define TINYRPC_HTTP_ADMIN_SERVER_HPP

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/config_apply.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/version.hpp"

namespace tinyrpc::http {

// Deployment policy for the admin plane.
//
// The plane reads live configuration and can change traffic shaping parameters,
// so the defaults keep it on the loopback interface and refuse to bind anywhere
// else until the operator says so explicitly. As soon as it is bound beyond the
// loopback interface a bearer token is mandatory: an unauthenticated admin port
// is a remote configuration write, not a convenience.
struct AdminServerOptions {
    // Bearer token required on /metrics and /admin/*. Empty means no token, which
    // is only accepted while the plane stays on the loopback interface.
    std::string auth_token;

    // Allow binding an address that is not on the loopback interface. Requires a
    // non-empty auth_token.
    bool allow_remote = false;

    // Also guard /health and /ready. Off by default so a probe needs no secret; these
    // routes reveal nothing but liveness and readiness.
    bool protect_health = false;

    // A record layer for the admin plane. Null serves plaintext, which is the loopback
    // default: the token never leaves the host. Set this and the plane speaks TLS, and
    // a remote bind becomes possible without the token crossing the network in clear.
    std::shared_ptr<tls::Context> tls;

    // Allow a remote bind without TLS. Off by default, because a bearer token sent in
    // clear text over an untrusted network is a token someone else now has; an operator
    // that really wants it can say so and gets a warning in the log.
    bool allow_plaintext_remote = false;

    // Readiness verdict answered by GET /ready. Null means "ready whenever the plane is
    // serving". An application wires this to "every dependency is up and the server is
    // not draining", which is what separates a probe that should restart the pod from
    // one that should only take it out of rotation.
    std::function<bool()> readiness;
};

// Admin API on top of HttpServer:
//   GET  /health          liveness probe, "ok"
//   GET  /metrics         Prometheus text from the registry
//   GET  /admin/config    {"version":n,"config":{...}}
//   POST /admin/config    applies an allowlisted JSON object, bumps the version
//   GET  /admin/status    what this process is: build, uptime, counters, drain state
//   POST /admin/drain     leaves the rotation on purpose; idempotent and audited
//
// Only safety relevant parameters are hot updatable. High risk settings (the
// listen port, frame size limits) are rejected with CONFIG_READ_ONLY, and every
// value is range checked before the change becomes visible.
class AdminServer {
public:
    using ChangeCallback = std::function<void(std::uint64_t version,
                                              const std::map<std::string, std::string>& config)>;

    AdminServer(EpollReactor& reactor, metrics::Registry& registry,
                AdminServerOptions options = AdminServerOptions{})
        : http_(reactor, http_options_for(options)),
          registry_(registry),
          options_(std::move(options)) {
        readiness_ = options_.readiness;
        http_.route(HttpMethod::GET, "/health", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            HttpResponse response;
            response.body = "ok";
            return response;
        });
        // Readiness is a different question from liveness: a process that answers /health
        // but cannot serve traffic should leave the rotation without being restarted. The
        // answer comes from the application (typically "the RPC server is not draining"),
        // and while the plane itself is draining HttpServer::dispatch answers 503 before
        // this route is even reached.
        http_.route(HttpMethod::GET, "/ready", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            HttpResponse response;
            const bool serving = ready();
            response.status = serving ? 200 : 503;
            response.content_type = "text/plain; charset=utf-8";
            response.body = serving ? "ready" : "draining";
            return response;
        });
        http_.route(HttpMethod::GET, "/metrics", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            if (refresher_) {
                refresher_(registry_);
            }
            HttpResponse response;
            response.content_type = "text/plain; version=0.0.4; charset=utf-8";
            response.body = registry_.render();
            return response;
        });
        http_.route(HttpMethod::GET, "/admin/config", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            return render_config();
        });
        http_.route(HttpMethod::POST, "/admin/config", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            return apply_config(request);
        });
        // Read only, paged by sequence. The route exists whether or not a log is attached,
        // and says which it is: an empty page and a missing log are different answers, and
        // an operator should not have to guess which one they got.
        http_.route(HttpMethod::GET, "/admin/audit", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            return render_audit(request);
        });
        // What the process is, answered in one place. Before this route existed an operator
        // had to read the build off the deployed package, the uptime off the process table and
        // the configuration version off /admin/config, then work out from /ready whether the
        // instance had already been asked to leave.
        http_.route(HttpMethod::GET, "/admin/status", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            return render_status();
        });
        // Leaving the rotation on purpose, without a signal and without closing the socket. A
        // rolling restart needs those two steps apart: stop being sent work, then die.
        http_.route(HttpMethod::POST, "/admin/drain", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            return request_drain(request);
        });
    }

    // Refuses a bind address that would expose the plane beyond the loopback
    // interface without the operator's consent, or without a token to protect it.
    Expected<void> start(std::string_view ip, std::uint16_t port) {
        if (!is_loopback_address(ip)) {
            if (!options_.allow_remote) {
                TINYRPC_LOG_ERROR("refusing to bind the admin plane on %s: allow_remote is off",
                                  std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (options_.auth_token.empty()) {
                TINYRPC_LOG_ERROR("refusing to bind the admin plane on %s without an auth token",
                                  std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (options_.tls == nullptr && !options_.allow_plaintext_remote) {
                TINYRPC_LOG_ERROR(
                    "refusing to bind the admin plane on %s in plaintext: the token would cross "
                    "the network in clear; install a tls context or set allow_plaintext_remote",
                    std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (options_.tls == nullptr) {
                TINYRPC_LOG_WARN(
                    "admin plane on %s is plaintext beyond loopback: the token is "
                    "readable on the wire",
                    std::string(ip).c_str());
            }
        }
        const Expected<void> listening = http_.start(ip, port);
        if (listening.has_value()) {
            started_ms_.store(monotonic_ms(), std::memory_order_release);
        }
        return listening;
    }

    void stop() { http_.stop(); }

    // Stops serving and waits for in-flight responses; the reactor owner still
    // calls stop() after its loop exits. Both /ready and every request answered while
    // this runs say 503, so a probe takes the instance out of rotation before it stops
    // answering at all.
    void drain(std::chrono::milliseconds grace) { http_.drain(grace); }

    // True once POST /admin/drain was accepted. Deliberately separate from http_.draining():
    // the plane can have been asked to leave the rotation while the socket it answers on is
    // still open, and that state is exactly where a rolling restart wants to spend its time.
    bool drain_requested() const noexcept {
        return drain_requested_.load(std::memory_order_acquire);
    }

    // Runs once, on the reactor thread, when a drain request is first accepted. The plane does
    // not stop itself: it tells the application "stop sending me work", and the application
    // decides whether that means marking the RPC server draining, failing a load balancer
    // check, or scheduling a shutdown after `grace`.
    void set_drain_handler(std::function<void(std::chrono::milliseconds)> handler) {
        std::lock_guard<std::mutex> lock(mutex_);
        drain_handler_ = std::move(handler);
    }

    // Facts only the application knows, rendered under "extra" in GET /admin/status. Values are
    // strings: the plane does not guess whether "3" is a count or a name, and a supervisor that
    // wants a number can parse one. Keep the callback a cheap read -- it runs on the reactor
    // thread while the request is being answered.
    void set_status_source(std::function<std::map<std::string, std::string>()> source) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_source_ = std::move(source);
    }

    // Whole seconds since start(); zero before the plane is listening, because a process that
    // has not bound a port yet has no uptime to report.
    std::uint32_t uptime_seconds() const noexcept {
        const long long started = started_ms_.load(std::memory_order_acquire);
        if (started == 0) {
            return 0;
        }
        const long long elapsed = monotonic_ms() - started;
        return elapsed <= 0 ? 0U : static_cast<std::uint32_t>(elapsed / 1000);
    }

    // Replaces the readiness verdict. Safe to call before start(); the callback runs on
    // the reactor thread, so it must be a cheap read of state the application publishes.
    void set_readiness(std::function<bool()> readiness) { readiness_ = std::move(readiness); }

    // The same verdict /ready answers with, for tests and for a supervisor that wants it
    // without a request.
    bool ready() const {
        // A drain requested through the plane counts as not ready even though the socket is
        // still open: a supervisor can take this instance out of rotation before anything
        // closes it, which is the whole point of having the two steps apart.
        return !drain_requested_.load(std::memory_order_acquire) && !http_.draining() &&
               (readiness_ == nullptr || readiness_());
    }

    std::uint16_t port() const noexcept { return http_.port(); }

    HttpServer& http() noexcept { return http_; }

    // Called on every /metrics scrape before rendering, so gauges that are
    // computed from live server state stay current without a background task.
    // The callback runs on a reactor thread with the registry locked inside
    // each set_gauge call; keep it free of blocking work.
    void set_metrics_refresher(std::function<void(metrics::Registry&)> refresher) {
        refresher_ = std::move(refresher);
    }

    std::uint64_t version() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return version_;
    }

    std::string value(std::string_view key) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = config_.find(std::string(key));
        return iterator == config_.end() ? std::string() : iterator->second;
    }

    void set_change_callback(ChangeCallback callback) { on_change_ = std::move(callback); }

    // Attaches the ring that GET /admin/audit pages over. Unless a sink is set separately,
    // configuration changes are written into the same ring, so the answer to "who changed
    // this" is in the same place as "who called this".
    void attach_audit_log(std::shared_ptr<audit::RingLog> log) {
        std::lock_guard<std::mutex> lock(mutex_);
        audit_log_ = std::move(log);
        if (audit_sink_ == nullptr && audit_log_ != nullptr) {
            audit_sink_ = [log = audit_log_](const audit::Record& record) { log->append(record); };
        }
    }

    // Replaces where audit records go. An application that wants a durable copy wires a
    // fan-out of the ring and a RotatingFile here; the ring is still what the endpoint
    // reads, so both are usually attached.
    void set_audit_sink(audit::Sink sink) {
        std::lock_guard<std::mutex> lock(mutex_);
        audit_sink_ = std::move(sink);
    }

    // Wires the component applier. This is the half of E4 the admin plane was missing: the
    // snapshot it writes and the version it bumps are only real once something adopts them,
    // and a key nobody adopts is reported in the response instead of silently kept.
    void set_config_applier(std::shared_ptr<governance::ConfigApplier> applier) {
        std::lock_guard<std::mutex> lock(mutex_);
        applier_ = std::move(applier);
    }

    // Allowlisted keys: name -> allowed value kind. Anything else, including the
    // read only high risk settings, is rejected.
    static bool is_allowed_key(std::string_view key) noexcept {
        return key == "log.level" || key == "circuit_breaker.failure_threshold" ||
               key == "circuit_breaker.open_window_ms" || key == "rate_limiter.rate_per_second" ||
               key == "rate_limiter.burst" || key == "rate_limiter.identity_rate_per_second" ||
               key == "rate_limiter.identity_burst" || key == "rate_limiter.identity_max_keys" ||
               key == "load_balancer.failure_threshold" ||
               key == "load_balancer.isolation_window_ms";
    }

    static bool is_read_only_key(std::string_view key) noexcept {
        return key == "server.listen_port" || key == "server.max_frame_size" ||
               key == "server.endpoint" || key == "rpc.frame_max_size";
    }

private:
    // Default and maximum grace a POST /admin/drain may ask for. Five seconds is long enough for
    // an in-flight admin request and short enough that a mistake does not hold a pod; the ceiling
    // keeps a typo from parking an instance in a draining state for days.
    static constexpr long long DRAIN_DEFAULT_GRACE_MS = 5000;
    static constexpr long long DRAIN_MAX_GRACE_MS = 300000;

    // Wires the plane's byte stream. A TLS context turns the plane into an HTTPS
    // endpoint without any route, parser or keep-alive rule changing underneath it.
    static HttpServer::Options http_options_for(const AdminServerOptions& options) {
        HttpServer::Options http_options;
        if (options.tls != nullptr) {
            http_options.transport_factory = tls::make_transport_factory(options.tls);
        }
        return http_options;
    }

    // True for the loopback interface in the forms start() can be handed: the
    // 127.0.0.0/8 block, the IPv6 loopback and the usual name for either.
    static bool is_loopback_address(std::string_view ip) noexcept {
        if (ip == "::1" || ip == "localhost") {
            return true;
        }
        return ip.size() >= 4 && ip.substr(0, 4) == "127.";
    }

    // Compares without an early exit so the position of the first wrong byte does
    // not decide how long the comparison runs. The length still leaks, which is
    // fine: token length is a deployment constant, not a secret.
    static bool constant_time_equal(std::string_view left, std::string_view right) noexcept {
        if (left.size() != right.size()) {
            return false;
        }
        unsigned char difference = 0;
        for (std::size_t index = 0; index < left.size(); ++index) {
            difference |= static_cast<unsigned char>(left[index] ^ right[index]);
        }
        return difference == 0;
    }

    static HttpResponse unauthorized_response() {
        HttpResponse response;
        response.status = 401;
        response.content_type = "application/json";
        response.headers.emplace_back("WWW-Authenticate", "Bearer");
        response.body = "{\"error\":\"unauthorized\"}";
        return response;
    }

    // Empty optional means "allowed". A token is checked on every route except the two
    // probes, whose answers are constants and whose callers are usually supervisors that
    // have no credentials to offer.
    std::optional<HttpResponse> authorize(const HttpRequest& request) const {
        // Both probes answer a constant and are usually called by a supervisor that has
        // no credentials, so the same rule applies to both.
        const bool public_probe =
            (request.path == "/health" || request.path == "/ready") && !options_.protect_health;
        if (public_probe || options_.auth_token.empty()) {
            return std::nullopt;
        }
        const std::string* header = request.header("authorization");
        if (header == nullptr) {
            return unauthorized_response();
        }
        constexpr std::string_view scheme = "Bearer ";
        const std::string_view value = *header;
        if (value.size() <= scheme.size() ||
            !HttpRequest::equals_ignore_case(value.substr(0, scheme.size()), scheme)) {
            return unauthorized_response();
        }
        if (!constant_time_equal(value.substr(scheme.size()), options_.auth_token)) {
            return unauthorized_response();
        }
        return std::nullopt;
    }

    static std::string json_escape(std::string_view text) {
        std::string output;
        output.reserve(text.size() + 2);
        for (const char character : text) {
            switch (character) {
                case '"':
                    output += "\\\"";
                    break;
                case '\\':
                    output += "\\\\";
                    break;
                case '\n':
                    output += "\\n";
                    break;
                case '\r':
                    output += "\\r";
                    break;
                case '\t':
                    output += "\\t";
                    break;
                default:
                    output += character;
                    break;
            }
        }
        return output;
    }

    static std::string normalize_value(const config::JsonValue& value) {
        if (value.is_string()) {
            const std::string_view text = value.as_string().value();
            return "\"" + json_escape(text) + "\"";
        }
        if (value.is_int()) {
            return std::to_string(value.as_int().value());
        }
        if (value.is_double()) {
            return std::to_string(value.as_double().value());
        }
        if (value.is_bool()) {
            return value.as_bool().value() ? "true" : "false";
        }
        return std::string();
    }

    static Expected<void> validate_value(std::string_view key, const config::JsonValue& value) {
        if (key == "log.level") {
            if (!value.is_string()) {
                return ErrorCode::CONFIG_TYPE_MISMATCH;
            }
            const std::string_view level = value.as_string().value();
            if (level != "trace" && level != "debug" && level != "info" && level != "warn" &&
                level != "error" && level != "fatal" && level != "off") {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "circuit_breaker.failure_threshold" ||
            key == "load_balancer.failure_threshold") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            if (parsed.value() < 1 || parsed.value() > 100000) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "circuit_breaker.open_window_ms" || key == "load_balancer.isolation_window_ms") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            if (parsed.value() < 1 || parsed.value() > 3600000) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "rate_limiter.rate_per_second") {
            const auto parsed = value.as_double();
            if (!parsed) {
                return parsed.error();
            }
            if (!(parsed.value() > 0.0) || parsed.value() > 1.0e9) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "rate_limiter.burst") {
            const auto parsed = value.as_double();
            if (!parsed) {
                return parsed.error();
            }
            if (parsed.value() < 1.0 || parsed.value() > 1.0e9) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "rate_limiter.identity_rate_per_second") {
            const auto parsed = value.as_double();
            if (!parsed) {
                return parsed.error();
            }
            if (!(parsed.value() > 0.0) || parsed.value() > 1.0e9) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "rate_limiter.identity_burst") {
            const auto parsed = value.as_double();
            if (!parsed) {
                return parsed.error();
            }
            if (parsed.value() < 1.0 || parsed.value() > 1.0e9) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "rate_limiter.identity_max_keys") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            // The table is memory an operator hands out; the ceiling keeps one typo from
            // turning a quota into an allocation the process cannot back.
            if (parsed.value() < 1 || parsed.value() > 65536) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }

    // A JSON object from already normalized values, used for the before/after halves of
    // an audit line.
    static std::string render_object(const std::map<std::string, std::string>& values) {
        std::string body = "{";
        bool first = true;
        for (const auto& entry : values) {
            if (!first) {
                body += ',';
            }
            first = false;
            body += "\"" + json_escape(entry.first) + "\":" + entry.second;
        }
        body += "}";
        return body;
    }

    static std::string render_names(const std::vector<std::string>& names) {
        std::string body;
        bool first = true;
        for (const std::string& name : names) {
            if (!first) {
                body += ',';
            }
            first = false;
            body += "\"" + json_escape(name) + "\"";
        }
        return body;
    }

    // Reads one decimal query parameter, defaulting to `fallback` when it is absent or is
    // not a number. A page request that a hand written curl gets slightly wrong should
    // answer a page, not a 400.
    static std::uint64_t query_number(std::string_view query, std::string_view name,
                                      std::uint64_t fallback) {
        std::size_t start = 0;
        while (start < query.size()) {
            const std::size_t end = query.find('&', start);
            const std::string_view pair = end == std::string_view::npos
                                              ? query.substr(start)
                                              : query.substr(start, end - start);
            const std::size_t equals = pair.find('=');
            if (equals != std::string_view::npos && pair.substr(0, equals) == name) {
                std::uint64_t value = 0;
                const std::string_view digits = pair.substr(equals + 1);
                const auto parsed =
                    std::from_chars(digits.data(), digits.data() + digits.size(), value);
                if (parsed.ec == std::errc() && parsed.ptr == digits.data() + digits.size()) {
                    return value;
                }
                return fallback;
            }
            if (end == std::string_view::npos) {
                break;
            }
            start = end + 1;
        }
        return fallback;
    }

    HttpResponse render_audit(const HttpRequest& request) const {
        std::shared_ptr<audit::RingLog> log;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            log = audit_log_;
        }
        HttpResponse response;
        response.content_type = "application/json";
        if (log == nullptr) {
            response.status = 404;
            response.body = "{\"error\":\"audit log not attached\"}";
            return response;
        }
        const std::uint64_t after = query_number(request.query, "after", 0);
        const std::size_t limit =
            static_cast<std::size_t>(query_number(request.query, "limit", AUDIT_PAGE_MAX_ENTRIES));
        const auto page = log->page(after, limit);
        response.body = "{\"entries\":[";
        bool first = true;
        std::uint64_t next = after;
        for (const auto& [sequence, record] : page) {
            if (!first) {
                response.body += ',';
            }
            first = false;
            response.body += audit::to_json(sequence, record);
            next = sequence;
        }
        response.body += "],\"next\":" + std::to_string(next) +
                         ",\"dropped\":" + std::to_string(log->dropped()) + "}";
        return response;
    }

    static long long monotonic_ms() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // One JSON object with the answers an operator asks for first: which build is running, how
    // long it has been up, which configuration version it is serving, whether it has been asked
    // to leave the rotation, and how much traffic the plane itself has seen. Counters come from
    // the HTTP server that serves this request, so `requests_total` includes the status call
    // itself -- a value that is off by one in a documented, always-positive direction.
    HttpResponse render_status() const {
        std::uint64_t config_version = 0;
        std::shared_ptr<audit::RingLog> log;
        std::function<std::map<std::string, std::string>()> source;
        std::string log_level;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            config_version = version_;
            log = audit_log_;
            source = status_source_;
            const auto iterator = config_.find("log.level");
            if (iterator != config_.end()) {
                log_level = iterator->second;
            }
        }
        std::map<std::string, std::string> extra;
        if (source) {
            extra = source();
        }
        const bool draining = drain_requested_.load(std::memory_order_acquire) || http_.draining();
        HttpResponse response;
        response.content_type = "application/json";
        std::string& body = response.body;
        body = "{\"build\":\"" + json_escape(tinyrpc::version()) + "\"";
        body += ",\"uptime_seconds\":" + std::to_string(uptime_seconds());
        body += ",\"config_version\":" + std::to_string(config_version);
        body += ",\"draining\":";
        body += draining ? "true" : "false";
        body += ",\"ready\":";
        body += ready() ? "true" : "false";
        body += ",\"requests_total\":" + std::to_string(http_.request_count());
        body += ",\"errors_total\":" + std::to_string(http_.error_count());
        body += ",\"connections\":" + std::to_string(http_.connection_count());
        body += ",\"active_requests\":" + std::to_string(http_.active_requests());
        if (log != nullptr) {
            body += ",\"audit_records\":" + std::to_string(log->size());
            body += ",\"audit_dropped\":" + std::to_string(log->dropped());
        }
        // The level this plane last accepted, omitted until something was set through it. That
        // is a different answer from the level the process started with, and the application
        // reports the real one through set_status_source().
        if (!log_level.empty()) {
            body += ",\"log_level\":" + log_level;
        }
        body += ",\"extra\":{";
        bool first = true;
        for (const auto& [key, value] : extra) {
            if (!first) {
                body += ',';
            }
            first = false;
            body += "\"" + json_escape(key) + "\":\"" + json_escape(value) + "\"";
        }
        body += "}}";
        return response;
    }

    // POST /admin/drain. Answers 202 before anything else happens to the process: the request is
    // accepted, the plane records it, and the application decides what draining means for the
    // components it owns. A second call answers the same way with "already":true and runs
    // nothing, so a retrying supervisor cannot stack shutdowns.
    HttpResponse request_drain(const HttpRequest& request) {
        HttpResponse response;
        response.content_type = "application/json";
        std::chrono::milliseconds grace{DRAIN_DEFAULT_GRACE_MS};
        if (!request.body.empty()) {
            const Expected<config::JsonValue> parsed = config::JsonParser::parse(request.body);
            if (!parsed.has_value() || !parsed.value().is_object()) {
                response.status = 400;
                response.body = "{\"error\":\"invalid json object\"}";
                return response;
            }
            if (const config::JsonValue* value = parsed.value().find("grace_ms")) {
                const auto parsed_grace = value->as_int();
                if (!parsed_grace.has_value()) {
                    response.status = 400;
                    response.body = "{\"error\":\"invalid value for grace_ms: " +
                                    std::string(tinyrpc::to_string(parsed_grace.error())) + "\"}";
                    return response;
                }
                if (parsed_grace.value() < 0 || parsed_grace.value() > DRAIN_MAX_GRACE_MS) {
                    response.status = 400;
                    response.body =
                        "{\"error\":\"invalid value for grace_ms: " +
                        std::string(tinyrpc::to_string(ErrorCode::CONFIG_VALUE_OUT_OF_RANGE)) +
                        "\"}";
                    return response;
                }
                grace = std::chrono::milliseconds(parsed_grace.value());
            }
        }

        const bool already = drain_requested_.exchange(true, std::memory_order_acq_rel);
        std::function<void(std::chrono::milliseconds)> handler;
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handler = drain_handler_;
            sink = audit_sink_;
        }
        if (!already && handler) {
            handler(grace);
        }
        if (!already && sink) {
            audit::Record record;
            record.service = "admin";
            record.method = "POST /admin/drain";
            record.caller = "admin-plane";
            record.scope = "admin.drain";
            record.detail = "grace_ms=" + std::to_string(grace.count());
            record.outcome = ErrorCode::OK;
            sink(record);
        }
        response.status = 202;
        response.body = "{\"draining\":true,\"grace_ms\":" + std::to_string(grace.count()) +
                        ",\"already\":" + (already ? "true" : "false") + "}";
        return response;
    }

    HttpResponse render_config() const {
        std::lock_guard<std::mutex> lock(mutex_);
        HttpResponse response;
        response.content_type = "application/json";
        response.body = "{\"version\":" + std::to_string(version_) + ",\"config\":{";
        bool first = true;
        for (const auto& entry : config_) {
            if (!first) {
                response.body += ',';
            }
            first = false;
            response.body += "\"" + json_escape(entry.first) + "\":" + entry.second;
        }
        response.body += "}}";
        return response;
    }

    HttpResponse apply_config(const HttpRequest& request) {
        HttpResponse response;
        response.content_type = "application/json";
        const Expected<config::JsonValue> parsed = config::JsonParser::parse(request.body);
        if (!parsed.has_value() || !parsed.value().is_object()) {
            response.status = 400;
            response.body = "{\"error\":\"invalid json object\"}";
            return response;
        }

        std::map<std::string, std::string> staged;
        for (const auto& [fst, snd] : *parsed.value().object_items()) {
            if (is_read_only_key(fst)) {
                response.status = 400;
                response.body = "{\"error\":\"read only key: " + json_escape(fst) + "\"}";
                return response;
            }
            if (!is_allowed_key(fst)) {
                response.status = 400;
                response.body = "{\"error\":\"unknown key: " + json_escape(fst) + "\"}";
                return response;
            }
            if (const Expected<void> valid = validate_value(fst, snd); !valid.has_value()) {
                response.status = 400;
                response.body = "{\"error\":\"invalid value for " + json_escape(fst) + ": " +
                                std::string(tinyrpc::to_string(valid.error())) + "\"}";
                return response;
            }
            staged[fst] = normalize_value(snd);
        }

        ChangeCallback callback;
        std::map<std::string, std::string> snapshot;
        std::map<std::string, std::string> before_values;
        std::uint64_t version = 0;
        std::shared_ptr<governance::ConfigApplier> applier;
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // The old values of exactly the keys this request changes, captured before
            // they are overwritten: "before" is the half of an audit line that makes it
            // possible to undo a mistake.
            for (const auto& [key, value] : staged) {
                const auto iterator = config_.find(key);
                before_values[key] =
                    iterator == config_.end() ? std::string("null") : iterator->second;
            }
            // Copied rather than moved: the staged values are read again below for the
            // audit detail and handed to the applier, and a moved-from string is an empty
            // one, which is how a first cut managed to audit a change into nothing.
            for (const auto& [key, value] : staged) {
                config_[key] = value;
            }
            version_ += 1;
            version = version_;
            snapshot = config_;
            callback = on_change_;
            applier = applier_;
            sink = audit_sink_;
        }

        governance::ConfigApplier::Result adopted;
        if (applier != nullptr) {
            adopted = applier->apply(version, staged);
        }
        if (callback) {
            callback(version, snapshot);
        }
        if (sink) {
            audit::Record record;
            record.service = "admin";
            record.method = "POST /admin/config";
            record.caller = "admin-plane";
            record.scope = "admin.config";
            record.detail =
                "before=" + render_object(before_values) + " after=" + render_object(staged);
            record.outcome = ErrorCode::OK;
            sink(record);
        }

        response.body = "{\"version\":" + std::to_string(version) +
                        ",\"applied\":" + std::to_string(staged.size()) +
                        ",\"adopted\":" + std::to_string(adopted.adopted) + ",\"unadopted\":[" +
                        render_names(adopted.unadopted) + "]}";
        return response;
    }

    HttpServer http_;
    metrics::Registry& registry_;
    AdminServerOptions options_;
    // The live verdict behind /ready; separate from options_ because set_readiness() may
    // replace it at any time.
    std::function<bool()> readiness_;
    std::function<void(metrics::Registry&)> refresher_;

    mutable std::mutex mutex_;
    std::map<std::string, std::string> config_;
    std::uint64_t version_ = 0;
    ChangeCallback on_change_;
    std::shared_ptr<governance::ConfigApplier> applier_;
    std::shared_ptr<audit::RingLog> audit_log_;
    audit::Sink audit_sink_;
    std::function<void(std::chrono::milliseconds)> drain_handler_;
    std::function<std::map<std::string, std::string>()> status_source_;
    std::atomic<bool> drain_requested_{false};
    // Milliseconds on the steady clock when start() succeeded; zero until then.
    std::atomic<long long> started_ms_{0};
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_ADMIN_SERVER_HPP
