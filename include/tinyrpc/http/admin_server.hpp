#ifndef TINYRPC_HTTP_ADMIN_SERVER_HPP
#define TINYRPC_HTTP_ADMIN_SERVER_HPP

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

    // Also guard /health. Off by default so a liveness probe needs no secret; the
    // route reveals nothing but process liveness.
    bool protect_health = false;
};

// Admin API on top of HttpServer:
//   GET  /health          liveness probe, "ok"
//   GET  /metrics         Prometheus text from the registry
//   GET  /admin/config    {"version":n,"config":{...}}
//   POST /admin/config    applies an allowlisted JSON object, bumps the version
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
        : http_(reactor), registry_(registry), options_(std::move(options)) {
        http_.route(HttpMethod::GET, "/health", [this](const HttpRequest& request) {
            if (const auto denied = authorize(request)) {
                return *denied;
            }
            HttpResponse response;
            response.body = "ok";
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
        }
        return http_.start(ip, port);
    }

    void stop() { http_.stop(); }

    // Stops serving and waits for in-flight responses; the reactor owner still
    // calls stop() after its loop exits.
    void drain(std::chrono::milliseconds grace) { http_.drain(grace); }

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
               key == "rate_limiter.burst" || key == "load_balancer.failure_threshold" ||
               key == "load_balancer.isolation_window_ms";
    }

    static bool is_read_only_key(std::string_view key) noexcept {
        return key == "server.listen_port" || key == "server.max_frame_size" ||
               key == "server.endpoint" || key == "rpc.frame_max_size";
    }

private:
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

    // Empty optional means "allowed". A token is checked on every route except
    // /health, whose answer is a constant and whose caller is usually a probe that
    // has no credentials to offer.
    std::optional<HttpResponse> authorize(const HttpRequest& request) const {
        const bool public_health = request.path == "/health" && !options_.protect_health;
        if (public_health || options_.auth_token.empty()) {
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
    std::function<void(metrics::Registry&)> refresher_;

    mutable std::mutex mutex_;
    std::map<std::string, std::string> config_;
    std::uint64_t version_ = 0;
    ChangeCallback on_change_;
    std::shared_ptr<governance::ConfigApplier> applier_;
    std::shared_ptr<audit::RingLog> audit_log_;
    audit::Sink audit_sink_;
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_ADMIN_SERVER_HPP
