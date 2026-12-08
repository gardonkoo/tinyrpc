#ifndef TINYRPC_HTTP_ADMIN_SERVER_HPP
#define TINYRPC_HTTP_ADMIN_SERVER_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "tinyrpc/config/json.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/epoll_reactor.hpp"

namespace tinyrpc::http {

// Admin API on top of HttpServer:
//   GET  /health          liveness probe, "ok"
//   GET  /metrics         Prometheus text from the registry
//   GET  /admin/config    {"version":n,"config":{...}}
//   POST /admin/config    applies an allowlisted JSON object, bumps the version
//
// Only safety relevant parameters are hot updateable. High risk settings (the
// listen port, frame size limits) are rejected with CONFIG_READ_ONLY, and every
// value is range checked before the change becomes visible.
class AdminServer {
public:
    using ChangeCallback = std::function<void(std::uint64_t version,
                                              const std::map<std::string, std::string>& config)>;

    AdminServer(EpollReactor& reactor, metrics::Registry& registry)
        : http_(reactor), registry_(registry) {
        http_.route(HttpMethod::GET, "/health", [](const HttpRequest&) {
            HttpResponse response;
            response.body = "ok";
            return response;
        });
        http_.route(HttpMethod::GET, "/metrics", [this](const HttpRequest&) {
            if (refresher_) {
                refresher_(registry_);
            }
            HttpResponse response;
            response.content_type = "text/plain; version=0.0.4; charset=utf-8";
            response.body = registry_.render();
            return response;
        });
        http_.route(HttpMethod::GET, "/admin/config",
                    [this](const HttpRequest&) { return render_config(); });
        http_.route(HttpMethod::POST, "/admin/config",
                    [this](const HttpRequest& request) { return apply_config(request); });
    }

    Expected<void> start(std::string_view ip, std::uint16_t port) { return http_.start(ip, port); }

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
        for (const auto& entry : *parsed.value().object_items()) {
            if (is_read_only_key(entry.first)) {
                response.status = 400;
                response.body = "{\"error\":\"read only key: " + json_escape(entry.first) + "\"}";
                return response;
            }
            if (!is_allowed_key(entry.first)) {
                response.status = 400;
                response.body = "{\"error\":\"unknown key: " + json_escape(entry.first) + "\"}";
                return response;
            }
            const Expected<void> valid = validate_value(entry.first, entry.second);
            if (!valid.has_value()) {
                response.status = 400;
                response.body = "{\"error\":\"invalid value for " + json_escape(entry.first) +
                                ": " + std::string(tinyrpc::to_string(valid.error())) + "\"}";
                return response;
            }
            staged[entry.first] = normalize_value(entry.second);
        }

        ChangeCallback callback;
        std::map<std::string, std::string> snapshot;
        std::uint64_t version = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& entry : staged) {
                config_[entry.first] = std::move(entry.second);
            }
            version_ += 1;
            version = version_;
            snapshot = config_;
            callback = on_change_;
        }
        if (callback) {
            callback(version, snapshot);
        }
        response.body = "{\"version\":" + std::to_string(version) +
                        ",\"applied\":" + std::to_string(staged.size()) + "}";
        return response;
    }

    HttpServer http_;
    metrics::Registry& registry_;
    std::function<void(metrics::Registry&)> refresher_;

    mutable std::mutex mutex_;
    std::map<std::string, std::string> config_;
    std::uint64_t version_ = 0;
    ChangeCallback on_change_;
};

}  // namespace tinyrpc::http

#endif  // TINYRPC_HTTP_ADMIN_SERVER_HPP
