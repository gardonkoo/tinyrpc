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
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/governance/internal/config_apply.hpp"
#include "tinyrpc/governance/runtime_config_binder.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http/http_server.hpp"
#include "tinyrpc/http/internal/auth_throttle.hpp"
#include "tinyrpc/http/internal/csrf_guard.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/reactor.hpp"
#include "tinyrpc/net/tls/handle.hpp"
#include "tinyrpc/net/tls/reloader.hpp"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/net/tls/tls_transport.hpp"
#include "tinyrpc/version.hpp"

namespace tinyrpc::http {

// What a credential may do on the admin plane.
//
// Declared in ascending order of privilege and compared as such: reading the configuration,
// applying a new one and taking the instance out of rotation are three different decisions,
// and the operator who needs the first should not have to hold a secret that can do the third.
enum class AdminRole { Viewer, Operator, Admin };

// How a POST /admin/config ended, as label values. Named rather than written at each return
// so the three places that record an attempt cannot drift into three spellings of one outcome.
inline constexpr char CONFIG_OUTCOME_APPLIED[] = "applied";
// The binder looked at the snapshot and turned it down: a policy decision, and the state the
// plane was in before the request is exactly the state after it.
inline constexpr char CONFIG_OUTCOME_REFUSED[] = "refused";
// The request never reached the binder: bad json, an unknown or read only key, a value out of
// range. Kept apart from refused because the operator's next move differs -- fix the request
// rather than argue with the policy.
inline constexpr char CONFIG_OUTCOME_INVALID[] = "invalid";

inline const char* admin_role_name(AdminRole role) noexcept {
    switch (role) {
        case AdminRole::Viewer:
            return "viewer";
        case AdminRole::Operator:
            return "operator";
        case AdminRole::Admin:
            return "admin";
    }
    return "viewer";
}

// One bearer secret, plus the two facts about it that a rotation needs and a secret alone cannot
// carry: what to call it, and when it stops working.
//
// `id` is a label, not a derivation. It is what the audit line names, so "which of this identity's
// keys was used" is answered by the log rather than by a guess, and so a rotation is visible as
// `tokens.added=k2 tokens.removed=k1` instead of two identical lines. Deriving the label from the
// secret would put secret-derived bytes in the log, which is the same thing the throttle table and
// the status page already refuse to do.
//
// The window is absolute epoch seconds and zero means "unbounded on this side": a secret without a
// lifetime is not the same as one that expired in 1970. Expiry takes effect for new requests; a
// request already inside the plane finishes on the authority it was admitted with.
struct AdminToken {
    std::string id;
    std::string secret;
    std::int64_t not_before = 0;
    std::int64_t expires_at = 0;

    AdminToken() = default;

    // Implicit on purpose: `{"secret"}`, `push_back(secret)` and `options.auth_token` all keep
    // working, so the lifecycle is an addition rather than a migration. Three sources because a
    // literal, a `std::string` and a `std::string_view` each need their own: only the literal can
    // reach `const char*` by a standard conversion, and the other two would otherwise tie.
    AdminToken(const char* value) : secret(value) {}
    AdminToken(std::string_view value) : secret(value) {}
    AdminToken(std::string value) : secret(std::move(value)) {}

    bool usable_at(std::int64_t now) const noexcept {
        return (not_before == 0 || now >= not_before) && (expires_at == 0 || now < expires_at);
    }
};

// One named caller of the admin plane.
//
// `tokens` is a set rather than a single secret so that a rotation is two edits instead of a
// coordinated restart: add the new token next to the old one, move the clients over, come back
// and drop the old one. During that window one identity legitimately answers to two secrets,
// which is why the field is a list and why the list is bounded.
struct AdminIdentity {
    std::string name;
    std::vector<AdminToken> tokens;
    AdminRole role = AdminRole::Admin;
};

// Deployment policy for the admin plane.
//
// The plane reads live configuration and can change traffic shaping parameters,
// so the defaults keep it on the loopback interface and refuse to bind anywhere
// else until the operator says so explicitly. As soon as it is bound beyond the
// loopback interface a bearer token is mandatory: an unauthenticated admin port
// is a remote configuration write, not a convenience.
struct AdminServerOptions {
    // The callers this plane recognises, each with its own name, role and set of tokens. Empty
    // means nobody is authenticated, which is only accepted while the plane stays on the
    // loopback interface.
    //
    // Replacing this table at runtime (`set_identities`) is how a token is rotated; the field
    // here is only the starting point.
    std::vector<AdminIdentity> identities;

    // Single shared secret, kept for the deployments and tests that have exactly one caller.
    // It becomes one identity named "default" with the admin role, so it is a shorthand rather
    // than a second mechanism; setting this and `identities` both makes `start()` refuse,
    // because two answers to "who is this" is a configuration mistake, not a merge.
    std::string auth_token;

    // Allow binding an address that is not on the loopback interface. Requires at least one
    // identity (or a non-empty auth_token).
    bool allow_remote = false;

    // Also guard /health and /ready. Off by default so a probe needs no secret; these
    // routes reveal nothing but liveness and readiness.
    bool protect_health = false;

    // The `[tls]` section the admin plane serves with. Disabled -- the default -- serves
    // plaintext, which the loopback default allows: the token never leaves the host. Enabled
    // and the plane speaks TLS, which is what makes a remote bind defensible without the token
    // crossing the network in clear.
    //
    // An assembly rather than a `Context` since `#157`: the plane reloads like every other
    // surface, and "is this encrypted" is one question with one answer (`tls.enabled()`).
    tls::Assembly tls{};

    // What POST /admin/tls/reload re-reads, and how the plane describes it. Default: nothing,
    // and the route answers "there is no material here" instead of claiming a reload.
    //
    // A hook rather than the `Assembly` itself, and the reason is a build rather than a taste.
    // `Assembly::reload_from_files()` is defined in `tls/assembly.hpp` and its body needs a
    // provider symbol that a `TINYRPC_ENABLE_TLS=OFF` build does not carry, so calling it from
    // this header would make a plaintext admin plane fail to link in exactly the build that has
    // no TLS. The application owns the material, so the application supplies the verb:
    //
    //     options.tls_reload.enabled  = assembly.enabled();
    //     options.tls_reload.provider = assembly.settings().provider;
    //     options.tls_reload.reload   = [assembly]() mutable {
    //         return assembly.reload_from_files();
    //     };
    //
    // The captured copy is what makes it work: an `Assembly` is a handle onto state a reload
    // swaps, so the servers holding other copies see the new engine on their next handshake. The
    // usual target is the workload's assembly rather than the plane's own -- admin normally runs
    // plaintext over the loopback, and the certificate that matters belongs to the RPC listeners.
    struct TlsReloadTarget {
        bool enabled = false;
        std::string provider;
        std::function<Expected<void>()> reload;
    };
    TlsReloadTarget tls_reload{};

    // Allow a remote bind without TLS. Off by default, because a bearer token sent in
    // clear text over an untrusted network is a token someone else now has; an operator
    // that really wants it can say so and gets a warning in the log.
    bool allow_plaintext_remote = false;

    // Readiness verdict answered by GET /ready. Null means "ready whenever the plane is
    // serving". An application wires this to "every dependency is up and the server is
    // not draining", which is what separates a probe that should restart the pod from
    // one that should only take it out of rotation.
    std::function<bool()> readiness;

    // The edge policy the public plane is enforcing, if the application installed one.
    //
    // Read only, and only at construction: GET /admin/config starts empty and grows one key per
    // POST, so without this the switch an operator is looking for would be invisible until they
    // already knew its name. Seeding copies the values that are in force; the write path stays
    // the applier's, so this pointer never becomes a second writer.
    std::shared_ptr<governance::EdgePolicy> edge_policy;

    // The binder that owns the live objects a posted snapshot may change.
    //
    // With this set, POST /admin/config decides before it writes: the binder runs its check
    // pass over the whole snapshot, and a snapshot it refuses is answered 400 with the key and
    // the reason, leaving the stored config, the version and every component on what they had.
    // Keys no binder entry claims still reach `set_config_applier`'s adopters, so the older
    // wiring keeps working for components that have not been registered here yet. The binder
    // runs on the admin connection's thread and returns before the response is written, so a
    // 200 means the change is already in force.
    std::shared_ptr<governance::RuntimeConfigBinder> config_binder;
};

// Admin API on top of HttpServer:
//   GET  /health          liveness probe, "ok"
//   GET  /metrics         Prometheus text from the registry
//   GET  /admin/config    {"version":n,"config":{...}}
//   POST /admin/config    applies an allowlisted JSON object, bumps the version
//   GET  /admin/status    what this process is: build, uptime, counters, drain state
//   POST /admin/drain     leaves the rotation on purpose; idempotent and audited
//   POST /admin/tls/reload re-reads the [tls] material; the timer's manual counterpart
//
// Only safety relevant parameters are hot updatable. High risk settings (the
// listen port, frame size limits) are rejected with CONFIG_READ_ONLY, and every
// value is range checked before the change becomes visible.
class AdminServer {
public:
    using ChangeCallback = std::function<void(std::uint64_t version,
                                              const std::map<std::string, std::string>& config)>;

    // Who presented the credential on this request. `name` is empty on a plane that has no
    // identities at all -- the loopback default -- which is also the only case in which the
    // audit line falls back to the plane's own name.
    //
    // `token_id` names which of that identity's tokens was presented, and is empty when the token
    // was configured without an id. It exists so "which key was used" is answered by the same line
    // as "who used it", which is the difference between seeing a rotation in the log and guessing
    // at one.
    struct Caller {
        std::string name;
        std::string token_id;
        AdminRole role = AdminRole::Admin;
    };

    AdminServer(Reactor& reactor, metrics::Registry& registry,
                AdminServerOptions options = AdminServerOptions{})
        : driver_holder_(reactor),
          http_(driver_holder_.get(), http_options_for(options)),
          registry_(registry),
          options_(std::move(options)) {
        initialize();
    }

    AdminServer(IoDriver& driver, metrics::Registry& registry,
                AdminServerOptions options = AdminServerOptions{})
        : driver_holder_(driver),
          http_(driver_holder_.get(), http_options_for(options)),
          registry_(registry),
          options_(std::move(options)) {
        initialize();
    }

    // The admin plane's table is fixed at compile time, so a refused registration is a
    // programming error rather than something a deployment can trigger. It is logged instead
    // of discarded: a plane that silently answers 404 on /health is harder to diagnose than a
    // startup line naming the duplicate.
    void register_route(HttpMethod method, std::string path, HttpServer::Handler handler) {
        const std::string token(method.token);
        const std::string target = path;
        const Expected<void> added = http_.route(method, std::move(path), std::move(handler));
        if (!added.has_value()) {
            const std::string reason(tinyrpc::to_string(added.error()));
            TINYRPC_LOG_ERROR("admin route %s %s refused: %s", token.c_str(), target.c_str(),
                              reason.c_str());
        }
    }

    void initialize() {
        readiness_ = options_.readiness;
        binder_ = std::move(options_.config_binder);
        identities_ =
            std::make_shared<const std::vector<AdminIdentity>>(initial_identities(options_));
        seed_edge_policy_defaults();
        register_route(HttpMethod::GET, "/health", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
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
        register_route(HttpMethod::GET, "/ready", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
                return *denied;
            }
            HttpResponse response;
            const bool serving = ready();
            response.status = serving ? codes::OK : codes::SERVICE_UNAVAILABLE;
            response.content_type = "text/plain; charset=utf-8";
            response.body = serving ? "ready" : "draining";
            return response;
        });
        register_route(HttpMethod::GET, "/metrics", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
                return *denied;
            }
            if (refresher_) {
                refresher_(registry_);
            }
            publish_config_metrics();
            HttpResponse response;
            response.content_type = "text/plain; version=0.0.4; charset=utf-8";
            response.body = registry_.render();
            return response;
        });
        register_route(HttpMethod::GET, "/admin/config", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
                return *denied;
            }
            return render_config();
        });
        register_route(HttpMethod::POST, "/admin/config", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Operator, caller)) {
                return *denied;
            }
            return apply_config(request, caller);
        });
        // Read only, paged by sequence. The route exists whether or not a log is attached,
        // and says which it is: an empty page and a missing log are different answers, and
        // an operator should not have to guess which one they got.
        register_route(HttpMethod::GET, "/admin/audit", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
                return *denied;
            }
            return render_audit(request);
        });
        // What the process is, answered in one place. Before this route existed an operator
        // had to read the build off the deployed package, the uptime off the process table and
        // the configuration version off /admin/config, then work out from /ready whether the
        // instance had already been asked to leave.
        register_route(HttpMethod::GET, "/admin/status", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Viewer, caller)) {
                return *denied;
            }
            return render_status();
        });
        // The manual half of the rotation story. The timer exists so a rotation happens without
        // anyone watching; this exists for the deployment that would rather push the moment its
        // secret manager finished writing, and for the operator who needs to prove to themselves
        // that the new chain is loadable before the interval comes round.
        register_route(HttpMethod::POST, "/admin/tls/reload", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Operator, caller)) {
                return *denied;
            }
            return request_tls_reload(request, caller);
        });
        // Leaving the rotation on purpose, without a signal and without closing the socket. A
        // rolling restart needs those two steps apart: stop being sent work, then die.
        register_route(HttpMethod::POST, "/admin/drain", [this](const HttpRequest& request) {
            Caller caller;
            if (const auto denied = authorize(request, AdminRole::Admin, caller)) {
                return *denied;
            }
            return request_drain(request, caller);
        });
    }

    // Refuses a bind address that would expose the plane beyond the loopback
    // interface without the operator's consent, or without a credential to protect it.
    Expected<void> start(std::string_view ip, std::uint16_t port) {
        // Two answers to "who is this caller" is a configuration mistake: one of them would
        // silently win, and the losing secret would keep working in the operator's head after
        // it stopped working on the wire.
        if (!options_.auth_token.empty() && !options_.identities.empty()) {
            TINYRPC_LOG_ERROR(
                "refusing to start the admin plane with both auth_token and identities set: "
                "give the single token a name in identities instead");
            return ErrorCode::INVALID_ARGUMENT;
        }
        const std::vector<AdminIdentity> configured = identities();
        if (const auto valid = validate_identities(configured); !valid) {
            TINYRPC_LOG_ERROR("refusing to start the admin plane: the identity table is invalid");
            return valid.error();
        }
        if (!is_loopback_address(ip)) {
            if (!options_.allow_remote) {
                TINYRPC_LOG_ERROR("refusing to bind the admin plane on %s: allow_remote is off",
                                  std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (configured.empty()) {
                TINYRPC_LOG_ERROR("refusing to bind the admin plane on %s without a credential",
                                  std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (!options_.tls.enabled() && !options_.allow_plaintext_remote) {
                TINYRPC_LOG_ERROR(
                    "refusing to bind the admin plane on %s in plaintext: the token would cross "
                    "the network in clear; install a tls context or set allow_plaintext_remote",
                    std::string(ip).c_str());
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (!options_.tls.enabled()) {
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

    // Wires the stricter half: a binder that can refuse a snapshot before it is stored. Both
    // may be attached -- the binder claims the keys it knows and the applier adopts the rest --
    // and either alone behaves exactly as it did before the other existed.
    void set_config_binder(std::shared_ptr<governance::RuntimeConfigBinder> binder) {
        std::lock_guard<std::mutex> lock(mutex_);
        binder_ = std::move(binder);
    }

    // The identity table as it stands now. Read under the lock and returned by value, so a
    // caller may hold it while a rotation happens underneath.
    std::vector<AdminIdentity> identities() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return identities_ == nullptr ? std::vector<AdminIdentity>() : *identities_;
    }

    // Credential attempts that failed, and of those, the ones answered `429` instead of `401`.
    // Two numbers because they answer different questions: a steady failure count is a client
    // holding the wrong secret, a refusal count that climbs is somebody working through a list.
    // Neither is reset by a rotation -- a plane that forgets an attempt when the table changes
    // would forget exactly the attempts that matter.
    std::uint64_t auth_failure_count() const noexcept {
        return auth_failures_.load(std::memory_order_relaxed);
    }

    std::uint64_t auth_throttled_count() const noexcept {
        return auth_throttled_.load(std::memory_order_relaxed);
    }

    // Credentials that matched a configured secret but could not be used: expired, or not valid
    // yet. Counted apart from `auth_failure_count` because the two mean different things -- a
    // failure is a wrong secret, this is the right secret presented at the wrong time, which is
    // what a rotation in progress looks like from the plane's side.
    std::uint64_t auth_expired_count() const noexcept {
        return auth_expired_.load(std::memory_order_relaxed);
    }

    // Mutations refused because they were shaped like something a page could have sent: a form
    // content type, an Origin that disagrees with the Host, or browser evidence with no header.
    // Its own counter because it answers a different question from the two above -- the caller was
    // authenticated, and the request was not the plane's idea of a request.
    std::uint64_t csrf_rejected_count() const noexcept {
        return csrf_rejected_.load(std::memory_order_relaxed);
    }

    // Replaces the whole table, which is the supported way to rotate a token: call this with the
    // new secret added to the identity, move the clients over, then call it again without the
    // old one. No restart, and no window in which a client that is mid-deploy cannot authenticate.
    //
    // Everything is validated before anything is published, so a rejected rotation leaves the
    // previous table serving. A plane that had only the single `auth_token` loses it here: after
    // this call the table is exactly what was passed.
    //
    // Either outcome is an audit event. A rotation is the moment a secret gains or loses
    // authority, and it arrives from the application rather than from a bearer -- which is why
    // this is the one event the plane records without a request, and why its caller is "process".
    Expected<void> set_identities(std::vector<AdminIdentity> table) {
        if (const auto valid = validate_identities(table); !valid) {
            record_identity_change("refused=" + std::string(tinyrpc::to_string(valid.error())) +
                                       " identities=" + std::to_string(table.size()),
                                   valid.error());
            return valid.error();
        }
        std::vector<AdminIdentity> previous;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (identities_ != nullptr) {
                previous = *identities_;
            }
            // A copy rather than a move: the table is small and the audit line describing the
            // change needs it after it is published.
            identities_ = std::make_shared<const std::vector<AdminIdentity>>(table);
        }
        if (!options_.auth_token.empty()) {
            TINYRPC_LOG_WARN(
                "the admin plane's single auth_token has been replaced by the identity table: "
                "the old token no longer authenticates");
        }
        record_identity_change(rotation_detail(previous, table), ErrorCode::OK);
        return {};
    }

    // Allowlisted keys: name -> allowed value kind. Anything else, including the
    // read only high risk settings, is rejected.
    static bool is_allowed_key(std::string_view key) noexcept {
        return key == "log.level" || key == "circuit_breaker.failure_threshold" ||
               key == "circuit_breaker.open_window_ms" || key == "rate_limiter.rate_per_second" ||
               key == "rate_limiter.burst" || key == "rate_limiter.identity_rate_per_second" ||
               key == "rate_limiter.identity_burst" || key == "rate_limiter.identity_max_keys" ||
               key == "load_balancer.failure_threshold" ||
               key == "load_balancer.isolation_window_ms" || key == "edge_policy.enabled" ||
               key == "edge_policy.max_connections_per_peer" ||
               key == "edge_policy.requests_per_second" ||
               key == "edge_policy.min_read_rate_bytes_per_second" ||
               key == "edge_policy.read_progress_grace_ms";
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

    // Publishes the edge policy's current values into the snapshot, so GET /admin/config
    // answers "what is this instance enforcing" rather than "nothing, until someone POSTs".
    // Only absent keys are filled: a value an operator already set, and the policy has already
    // adopted, is not overwritten by the seed.
    void seed_edge_policy_defaults() {
        const std::shared_ptr<governance::EdgePolicy> policy = options_.edge_policy;
        if (policy == nullptr) {
            return;
        }
        const governance::EdgePolicyOptions current = policy->options();
        const bool enabled = policy->enabled();
        std::lock_guard<std::mutex> lock(mutex_);
        config_.emplace("edge_policy.enabled", enabled ? "true" : "false");
        config_.emplace("edge_policy.max_connections_per_peer",
                        std::to_string(current.max_connections_per_peer));
        config_.emplace("edge_policy.requests_per_second",
                        std::to_string(current.requests_per_second));
        config_.emplace("edge_policy.min_read_rate_bytes_per_second",
                        std::to_string(current.min_read_rate_bytes_per_second));
        config_.emplace("edge_policy.read_progress_grace_ms",
                        std::to_string(current.read_progress_grace_ms));
    }

    // Wires the plane's byte stream. The assembly is handed straight to the HTTP server it
    // runs on, which resolves it -- one decision, in one place, for the admin plane too.
    static HttpServer::Options http_options_for(const AdminServerOptions& options) {
        HttpServer::Options http_options;
        http_options.tls = options.tls;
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

    // The clock the buckets are charged against. Monotonic, because a wall clock that steps
    // backwards would hand a caller a full bucket every time the host resynchronised.
    static std::uint64_t steady_now_ms() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    }

    // The clock expiry is read against, and the only place the plane consults a clock that can
    // step. It has to be the wall clock: "this key is valid until the end of the quarter" is a
    // calendar fact, not an interval, and a monotonic clock has no calendar. A step backwards can
    // therefore extend a token by the size of the step -- a bounded, visible misconfiguration,
    // which is the right trade against a token that never expires because the host rebooted.
    static std::int64_t now_seconds() noexcept {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }

    // Answered instead of 401 once the attempt budget is spent. A distinct status because the
    // client's next move differs: a 401 means the secret is wrong, this means stop and wait.
    static HttpResponse too_many_requests_response() {
        HttpResponse response;
        response.status = codes::TOO_MANY_REQUESTS;
        response.content_type = "application/json";
        response.headers.emplace_back("Retry-After",
                                      std::to_string(ADMIN_AUTH_RETRY_AFTER_SECONDS));
        response.body = "{\"error\":\"too_many_requests\"}";
        return response;
    }

    // What the audit trail calls the method: the verb and the path together, because two
    // records that differ only by verb are the one pair a reader will confuse.
    static std::string request_method(const HttpRequest& request) {
        std::string method(request.method.token);
        method += ' ';
        method += request.path;
        return method;
    }

    // A refused credential, written down. `announce` is the throttle's verdict: the first refusal
    // of an episode is recorded, the rest are counted instead. That bound is not politeness -- the
    // audit ring is finite, and a guesser able to flush it would erase the record of what the
    // operator did, which is the one thing the ring exists for.
    //
    // The caller is "anonymous" on purpose: nobody authenticated, and naming the plane or leaving
    // the field empty would both read as if somebody had.
    void audit_auth_failure(const HttpRequest& request, ErrorCode outcome, std::string_view detail,
                            bool announce) {
        if (!announce) {
            return;
        }
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (!sink) {
            return;
        }
        audit::Record record =
            audit_record(request, Caller{}, request_method(request), "admin.auth");
        record.caller = "anonymous";
        record.detail = std::string(detail);
        record.outcome = outcome;
        sink(record);
    }

    // One failed attempt: counted, charged, written down, and answered 401 or 429. Charging
    // happens after the comparison and not before, which is what keeps a correct credential
    // untouched no matter how much guessing the plane has seen -- and what makes it safe to
    // charge a whole source address, since a caller sharing that address with a guesser is never
    // refused for saying the right thing.
    HttpResponse refuse_credential(const HttpRequest& request) {
        auth_failures_.fetch_add(1, std::memory_order_relaxed);
        const internal::AuthThrottle::Verdict verdict =
            auth_throttle_.charge(request.peer, steady_now_ms());
        if (!verdict.allowed) {
            auth_throttled_.fetch_add(1, std::memory_order_relaxed);
            TINYRPC_LOG_WARN("admin plane answered 429: too many failed attempts from %s",
                             request.peer.empty() ? "an unnamed source" : request.peer.c_str());
            audit_auth_failure(request, ErrorCode::RESOURCE_EXHAUSTED,
                               "attempt budget spent for this source", verdict.announce);
            return too_many_requests_response();
        }
        audit_auth_failure(request, ErrorCode::UNAUTHENTICATED, "credential rejected",
                           verdict.announce);
        return unauthorized_response();
    }

    static HttpResponse unauthorized_response() {
        HttpResponse response;
        response.status = codes::UNAUTHORIZED;
        response.content_type = "application/json";
        response.headers.emplace_back("WWW-Authenticate", "Bearer");
        response.body = "{\"error\":\"unauthorized\"}";
        return response;
    }

    // A recognised caller asking for something its role does not cover. Separate from 401 on
    // purpose: the credential is valid, so a client should not rotate it -- the request is the
    // wrong one, and the answer names what it would have needed.
    HttpResponse forbidden_response(const HttpRequest& request, const Caller& caller,
                                    AdminRole required) {
        HttpResponse response;
        response.status = codes::FORBIDDEN;
        response.content_type = "application/json";
        response.body = std::string(R"({"error":"forbidden","identity":)") + "\"" +
                        json_escape(caller.name) + "\"" + R"(,"role":")" +
                        admin_role_name(caller.role) + R"(","required":")" +
                        admin_role_name(required) + "\"}";
        // A valid credential used for the wrong verb is exactly the event a "who tried what"
        // question is about, so it is always recorded rather than gated like a guess: the caller
        // is authenticated, which puts it outside the flood the throttle bounds.
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (sink) {
            audit::Record record =
                audit_record(request, caller, request_method(request), "admin.auth");
            record.detail = "required=" + std::string(admin_role_name(required));
            record.outcome = ErrorCode::PERMISSION_DENIED;
            sink(record);
        }
        return response;
    }

    // A credential that matched but cannot be used yet, or any more. Answered like a wrong secret
    // -- 401, nothing reveals whether the token exists -- and recorded like an authenticated
    // event, because it is one: the identity and the token id are known, and during a rotation the
    // operator needs exactly that pair in the log.
    HttpResponse refuse_unusable_token(const HttpRequest& request, const AdminIdentity& identity,
                                       const AdminToken& token, std::int64_t now) {
        auth_expired_.fetch_add(1, std::memory_order_relaxed);
        const bool expired = token.expires_at != 0 && now >= token.expires_at;
        TINYRPC_LOG_WARN("admin plane answered 401: token %s of identity %s is %s",
                         token.id.empty() ? "(unnamed)" : token.id.c_str(), identity.name.c_str(),
                         expired ? "expired" : "not valid yet");
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (sink) {
            audit::Record record =
                audit_record(request, Caller{identity.name, token.id, identity.role},
                             request_method(request), "admin.auth");
            record.detail = expired ? "token expired at " + std::to_string(token.expires_at)
                                    : "token not valid before " + std::to_string(token.not_before);
            record.outcome = ErrorCode::UNAUTHENTICATED;
            sink(record);
        }
        return unauthorized_response();
    }

    // Who the request is, and whether that identity may do what the route needs. Empty optional
    // means "allowed"; the caller is filled in either way, so an audit line can name the identity
    // that acted instead of the plane.
    //
    // The two probes answer a constant and are usually called by a supervisor that has no
    // credentials, so they are checked against nothing unless `protect_health` asks otherwise.
    std::optional<HttpResponse> authorize(const HttpRequest& request, AdminRole required,
                                          Caller& caller) {
        const bool public_probe =
            (request.path == "/health" || request.path == "/ready") && !options_.protect_health;
        // A copy of the pointer, not of the table: a rotation swaps the pointer under the lock
        // and this request keeps reading the table it started with.
        std::shared_ptr<const std::vector<AdminIdentity>> table;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            table = identities_;
        }
        if (table == nullptr || table->empty()) {
            caller = Caller{};
            return std::nullopt;
        }
        if (public_probe) {
            caller = Caller{};
            return std::nullopt;
        }
        const std::string* header = request.header("authorization");
        if (header == nullptr) {
            return refuse_credential(request);
        }
        constexpr std::string_view scheme = "Bearer ";
        const std::string_view value = *header;
        if (value.size() <= scheme.size() ||
            !HttpRequest::equals_ignore_case(value.substr(0, scheme.size()), scheme)) {
            return refuse_credential(request);
        }
        const std::string_view presented = value.substr(scheme.size());
        // Every token of every identity is compared, and a match does not end the scan: the
        // time this takes is the number of configured secrets, which is public configuration,
        // rather than the position of the identity that matched.
        const AdminIdentity* matched = nullptr;
        const AdminToken* matched_token = nullptr;
        for (const AdminIdentity& identity : *table) {
            for (const AdminToken& token : identity.tokens) {
                const bool equal = constant_time_equal(presented, token.secret);
                if (equal && matched == nullptr) {
                    matched = &identity;
                    matched_token = &token;
                }
            }
        }
        if (matched == nullptr) {
            return refuse_credential(request);
        }
        // The secret is right, so this is not a guess: a client that missed a rotation, or one
        // whose key has not started yet. It is answered 401 and recorded by name, but it does not
        // spend the guess budget -- charging it would let a stale deployment lock out everyone
        // sharing its address, which is the failure mode the throttle exists to avoid, not to
        // create.
        const std::int64_t now = now_seconds();
        if (!matched_token->usable_at(now)) {
            return refuse_unusable_token(request, *matched, *matched_token, now);
        }
        caller.name = matched->name;
        caller.role = matched->role;
        caller.token_id = matched_token->id;
        if (static_cast<int>(matched->role) < static_cast<int>(required)) {
            return forbidden_response(request, caller, required);
        }
        // Last, and only for the caller who is otherwise allowed to do this: a stranger who is
        // refused here for a browser's mistake would be told which of two things was wrong with a
        // request that was never authenticated. The check is inside `authorize` rather than in
        // each handler so a mutating route added later inherits it.
        if (const auto refused = check_csrf(request, caller)) {
            return refused;
        }
        return std::nullopt;
    }

    // A mutation that a page could have produced. Answered with the status that names the fix --
    // 415 for a form encoding, 403 for a page talking to the wrong host or one that cannot set a
    // header -- and recorded with the identity that made it, because the interesting case is an
    // operator's own browser, not an anonymous scanner.
    std::optional<HttpResponse> refuse_csrf(const HttpRequest& request, const Caller& caller,
                                            internal::CsrfVerdict verdict) {
        csrf_rejected_.fetch_add(1, std::memory_order_relaxed);
        const std::string_view reason = internal::CsrfGuard::reason(verdict);
        TINYRPC_LOG_WARN("admin plane refused a cross-site shaped %s: %s",
                         std::string(request_method(request)).c_str(), std::string(reason).c_str());
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (sink) {
            audit::Record record =
                audit_record(request, caller, request_method(request), "admin.csrf");
            record.detail = std::string(reason);
            record.outcome = verdict == internal::CsrfVerdict::simple_form
                                 ? ErrorCode::INVALID_ARGUMENT
                                 : ErrorCode::PERMISSION_DENIED;
            sink(record);
        }
        HttpResponse response;
        response.content_type = "application/json";
        if (verdict == internal::CsrfVerdict::simple_form) {
            response.status = codes::UNSUPPORTED_MEDIA_TYPE;
            response.body = R"({"error":"unsupported_media_type","required":"application/json"})";
            return response;
        }
        response.status = codes::FORBIDDEN;
        if (verdict == internal::CsrfVerdict::cross_origin) {
            response.body = R"({"error":"cross_origin"})";
            return response;
        }
        response.body = std::string(R"({"error":"missing_csrf_header","header":")") +
                        std::string(ADMIN_CSRF_HEADER) + "\"}";
        return response;
    }

    std::optional<HttpResponse> check_csrf(const HttpRequest& request, const Caller& caller) {
        internal::CsrfRequest probe;
        probe.method = request.method.token;
        if (const std::string* value = request.header("content-type")) {
            probe.content_type = *value;
        }
        if (const std::string* value = request.header("origin")) {
            probe.origin = *value;
        }
        if (const std::string* value = request.header("host")) {
            probe.host = *value;
        }
        if (const std::string* value = request.header(ADMIN_CSRF_HEADER)) {
            probe.csrf_header = !value->empty();
        }
        const internal::CsrfVerdict verdict = internal::CsrfGuard::inspect(probe);
        if (verdict == internal::CsrfVerdict::clean) {
            return std::nullopt;
        }
        return refuse_csrf(request, caller, verdict);
    }

    // The label a token is known by in the log and on the status page. An unnamed token is
    // `<unnamed>` rather than the empty string, so two of them in one detail line cannot read as a
    // formatting mistake.
    static std::string token_key(const AdminIdentity& identity, const AdminToken& token) {
        return identity.name + "/" + (token.id.empty() ? std::string("<unnamed>") : token.id);
    }

    static std::set<std::string> identity_names_of(const std::vector<AdminIdentity>& table) {
        std::set<std::string> names;
        for (const AdminIdentity& identity : table) {
            names.insert(identity.name);
        }
        return names;
    }

    static std::set<std::string> token_keys_of(const std::vector<AdminIdentity>& table) {
        std::set<std::string> keys;
        for (const AdminIdentity& identity : table) {
            for (const AdminToken& token : identity.tokens) {
                keys.insert(token_key(identity, token));
            }
        }
        return keys;
    }

    static std::string join_or_dash(const std::set<std::string>& values) {
        if (values.empty()) {
            return "-";
        }
        std::string joined;
        for (const std::string& value : values) {
            if (!joined.empty()) {
                joined.push_back(',');
            }
            joined += value;
        }
        return joined;
    }

    static std::set<std::string> difference(const std::set<std::string>& left,
                                            const std::set<std::string>& right) {
        std::set<std::string> only_in_left;
        for (const std::string& value : left) {
            if (right.find(value) == right.end()) {
                only_in_left.insert(value);
            }
        }
        return only_in_left;
    }

    // What changed in a rotation, in the terms an operator uses: which identities appeared or
    // disappeared, and which keys. Bounded by AUDIT_RECORD_MAX_TEXT when written, and deliberately
    // a summary rather than a dump -- a line that names every secret's id in full is a line that
    // stops being readable at the size of a real table.
    static std::string rotation_detail(const std::vector<AdminIdentity>& before,
                                       const std::vector<AdminIdentity>& after) {
        const std::set<std::string> names_before = identity_names_of(before);
        const std::set<std::string> names_after = identity_names_of(after);
        const std::set<std::string> keys_before = token_keys_of(before);
        const std::set<std::string> keys_after = token_keys_of(after);
        std::string detail =
            "identities=" + std::to_string(before.size()) + "->" + std::to_string(after.size());
        detail += " added=" + join_or_dash(difference(names_after, names_before));
        detail += " removed=" + join_or_dash(difference(names_before, names_after));
        detail += " tokens.added=" + join_or_dash(difference(keys_after, keys_before));
        detail += " tokens.removed=" + join_or_dash(difference(keys_before, keys_after));
        return detail;
    }

    void record_identity_change(std::string detail, ErrorCode outcome) {
        audit::Sink sink;
        std::uint64_t version = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
            version = version_;
        }
        if (!sink) {
            return;
        }
        audit::Record record;
        record.service = "admin";
        record.method = "set_identities";
        record.scope = "admin.identity";
        record.caller = "process";
        record.config_version = std::to_string(version);
        record.detail = std::move(detail);
        record.outcome = outcome;
        sink(record);
    }

    // Built once, from the options: the identity table is either the one passed in, or the
    // single legacy token given a name. Empty means an unauthenticated plane.
    static std::vector<AdminIdentity> initial_identities(const AdminServerOptions& options) {
        if (!options.identities.empty()) {
            return options.identities;
        }
        std::vector<AdminIdentity> table;
        if (!options.auth_token.empty()) {
            AdminIdentity identity;
            identity.name = "default";
            identity.tokens.emplace_back(options.auth_token);
            identity.role = AdminRole::Admin;
            table.push_back(std::move(identity));
        }
        return table;
    }

    // The invariants a table has to hold before it may serve: named, uniquely named, every
    // identity has at least one token, no token is shared between identities (a secret that
    // resolves to two roles is ambiguous, and ambiguity in an authorization check is a bug).
    static Expected<void> validate_identities(const std::vector<AdminIdentity>& table) {
        if (table.size() > ADMIN_MAX_IDENTITIES) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::set<std::string> names;
        std::set<std::string> tokens;
        for (const AdminIdentity& identity : table) {
            if (identity.name.empty() || identity.name.size() > ADMIN_MAX_IDENTITY_NAME_LENGTH) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (!names.insert(identity.name).second) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (identity.tokens.empty() || identity.tokens.size() > ADMIN_MAX_TOKENS_PER_IDENTITY) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            // Ids are unique within an identity and may be empty: an unnamed token authenticates,
            // it just cannot be told apart from its neighbours in the log. Making them mandatory
            // would break every existing table for a field that only improves the audit trail.
            std::set<std::string> ids;
            for (const AdminToken& token : identity.tokens) {
                if (token.secret.empty() || token.secret.size() > ADMIN_MAX_TOKEN_LENGTH) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
                if (token.id.size() > ADMIN_MAX_TOKEN_ID_LENGTH) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
                if (!token.id.empty() && !ids.insert(token.id).second) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
                if (token.not_before < 0 || token.expires_at < 0) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
                // A window that ends before it starts is a typo that would otherwise be read as
                // "always expired" at runtime, which is the hardest kind of misconfiguration to
                // diagnose from a 401.
                if (token.not_before != 0 && token.expires_at != 0 &&
                    token.not_before >= token.expires_at) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
                if (!tokens.insert(token.secret).second) {
                    return ErrorCode::INVALID_ARGUMENT;
                }
            }
        }
        return {};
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
        if (key == "edge_policy.enabled") {
            if (!value.is_bool()) {
                return ErrorCode::CONFIG_TYPE_MISMATCH;
            }
            return make_ok();
        }
        if (key == "edge_policy.max_connections_per_peer") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            // Zero is accepted on purpose: it is how an operator says "no per peer quota" while
            // keeping the policy installed for its other knobs.
            if (parsed.value() < 0 || parsed.value() > 65536) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "edge_policy.requests_per_second") {
            const auto parsed = value.as_double();
            if (!parsed) {
                return parsed.error();
            }
            if (parsed.value() < 0.0 || parsed.value() > 1.0e6) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "edge_policy.min_read_rate_bytes_per_second") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            // Zero is the default and means "no read budget": a client on a slow link is still
            // worth serving, so the judgement is something an operator turns on deliberately.
            if (parsed.value() < 0 || parsed.value() > 1000000000) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        if (key == "edge_policy.read_progress_grace_ms") {
            const auto parsed = value.as_int();
            if (!parsed) {
                return parsed.error();
            }
            // One hour. A window longer than that is not a read budget any more, it is a promise
            // to wait -- and the connection it is meant to bound would outlive its usefulness.
            if (parsed.value() < 0 || parsed.value() > 3600000) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            return make_ok();
        }
        return ErrorCode::CONFIG_KEY_NOT_FOUND;
    }

    // The name an audit line records. A plane with no identities has nobody to name -- the
    // loopback default -- and "admin-plane" is the honest answer for it. Every authenticated
    // request records the identity that acted, which is what makes "who changed this" a
    // question the ring can answer without correlating log lines.
    static std::string audit_caller(const Caller& caller) {
        return caller.name.empty() ? std::string("admin-plane") : caller.name;
    }

    // The fields every admin audit line carries, filled in one place so no handler has to
    // remember them and no two handlers disagree about what a field means. `role` is left empty
    // on a plane with no identities: nobody was authorized there, so naming a role would invent
    // a verdict that was never reached. The config version is read under the lock because a
    // concurrent POST /admin/config may be bumping it while this record is built.
    audit::Record audit_record(const HttpRequest& request, const Caller& caller, std::string method,
                               std::string scope) const {
        audit::Record record;
        record.service = "admin";
        record.method = std::move(method);
        record.scope = std::move(scope);
        record.caller = audit_caller(caller);
        if (!caller.name.empty()) {
            record.role = admin_role_name(caller.role);
        }
        record.token_id = caller.token_id;
        record.peer = request.peer;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            record.config_version = std::to_string(version_);
        }
        return record;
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
            response.status = codes::NOT_FOUND;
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
        std::vector<AdminIdentity> table;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            config_version = version_;
            log = audit_log_;
            source = status_source_;
            if (identities_ != nullptr) {
                table = *identities_;
            }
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
        // Names and roles only: a status page says who can call the plane, never what their
        // secrets are. `identities` is empty on an unauthenticated plane, which is exactly the
        // fact an operator wants to see there.
        body += ",\"identities\":[";
        for (std::size_t index = 0; index < table.size(); ++index) {
            if (index != 0) {
                body += ',';
            }
            body += "{\"name\":\"" + json_escape(table[index].name) + "\",\"role\":\"" +
                    admin_role_name(table[index].role) + "\"";
            // Which keys this identity has, by label and window. A status page that says "reader
            // can read" and stops there cannot answer "is the key I am about to drop still in use"
            // or "does this one expire before the rotation window ends", which are the two
            // questions an operator actually has. Ids, never secrets.
            body += ",\"tokens\":[";
            for (std::size_t token = 0; token < table[index].tokens.size(); ++token) {
                if (token != 0) {
                    body += ',';
                }
                const AdminToken& entry = table[index].tokens[token];
                body += "{\"id\":\"" + json_escape(entry.id) + "\"";
                body += ",\"not_before\":" + std::to_string(entry.not_before);
                body += ",\"expires_at\":" + std::to_string(entry.expires_at) + "}";
            }
            body += "]}";
        }
        body += "]";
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

    // POST /admin/tls/reload. Re-reads the material the process is already configured with; it
    // cannot change what that configuration says, because `enabled`, `provider` and `role` are the
    // properties of a running listener and the library refuses to change them under one. What it
    // can do is fail, and failing means one thing: the files on disk are not loadable right now.
    // The engine that is serving stays where it is, so the answer is a diagnosis rather than an
    // outage -- which is exactly why the route is worth having.
    HttpResponse request_tls_reload(const HttpRequest& request, const Caller& caller) {
        HttpResponse response;
        response.content_type = "application/json";
        const bool enabled = options_.tls_reload.enabled;
        const std::string& provider = options_.tls_reload.provider;
        // `enabled` without a hook is an application that forgot the verb, and it is answered the
        // same way as no target at all: nothing was read, and saying otherwise would be a lie the
        // next rotation would have to live with.
        const bool has_material = enabled && options_.tls_reload.reload;
        ErrorCode outcome = ErrorCode::OK;
        if (has_material) {
            const Expected<void> reloaded = options_.tls_reload.reload();
            if (!reloaded.has_value()) {
                outcome = reloaded.error();
            }
        }

        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (sink) {
            audit::Record record =
                audit_record(request, caller, "POST /admin/tls/reload", "admin.tls");
            record.detail = "provider=" + provider + (enabled ? "" : " tls=off");
            record.outcome = outcome;
            sink(record);
        }

        if (!has_material) {
            // Nothing was re-read, and saying otherwise would claim a file was opened that this
            // process has no reason to open. A plaintext plane answers plainly, and the counter
            // records the ask as "off" rather than leaving it looking like a failure.
            tls::note_reload(registry_, "admin", "off");
            response.body =
                "{\"reloaded\":false,\"tls\":false,\"provider\":\"" + json_escape(provider) + "\"}";
            return response;
        }
        // One counter for both paths, labelled by who asked: a dashboard that has to guess which
        // endpoint produced a reload is a dashboard that will one day blame the wrong one.
        tls::note_reload(registry_, "admin",
                         to_string(outcome == ErrorCode::OK ? tls::ReloadOutcome::Ok
                                                            : tls::ReloadOutcome::Failed));
        if (outcome != ErrorCode::OK) {
            response.status = codes::INTERNAL_SERVER_ERROR;
            response.body = "{\"reloaded\":false,\"tls\":true,\"error\":\"" +
                            json_escape(tinyrpc::to_string(outcome)) + "\"}";
            return response;
        }
        response.body =
            "{\"reloaded\":true,\"tls\":true,\"provider\":\"" + json_escape(provider) + "\"}";
        return response;
    }

    // POST /admin/drain. Answers 202 before anything else happens to the process: the request is
    // accepted, the plane records it, and the application decides what draining means for the
    // components it owns. A second call answers the same way with "already":true and runs
    // nothing, so a retrying supervisor cannot stack shutdowns.
    HttpResponse request_drain(const HttpRequest& request, const Caller& caller) {
        HttpResponse response;
        response.content_type = "application/json";
        std::chrono::milliseconds grace{DRAIN_DEFAULT_GRACE_MS};
        if (!request.body.empty()) {
            const Expected<config::JsonValue> parsed = config::JsonParser::parse(request.body);
            if (!parsed.has_value() || !parsed.value().is_object()) {
                response.status = codes::BAD_REQUEST;
                response.body = "{\"error\":\"invalid json object\"}";
                return response;
            }
            if (const config::JsonValue* value = parsed.value().find("grace_ms")) {
                const auto parsed_grace = value->as_int();
                if (!parsed_grace.has_value()) {
                    response.status = codes::BAD_REQUEST;
                    response.body = "{\"error\":\"invalid value for grace_ms: " +
                                    std::string(tinyrpc::to_string(parsed_grace.error())) + "\"}";
                    return response;
                }
                if (parsed_grace.value() < 0 || parsed_grace.value() > DRAIN_MAX_GRACE_MS) {
                    response.status = codes::BAD_REQUEST;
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
            audit::Record record =
                audit_record(request, caller, "POST /admin/drain", "admin.drain");
            record.detail = "grace_ms=" + std::to_string(grace.count());
            record.outcome = ErrorCode::OK;
            sink(record);
        }
        response.status = codes::ACCEPTED;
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

    // The version the process has adopted, refreshed on every scrape rather than written at
    // each apply: the gauge then reads the same number /admin/config reports, and a scrape
    // taken right after a restart does not depend on an apply having happened.
    void publish_config_metrics() {
        std::uint64_t version = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            version = version_;
        }
        (void)registry_.set_gauge("tinyrpc_admin_config_version",
                                  "Configuration version the process has adopted",
                                  static_cast<double>(version));
    }

    // One attempt, by outcome. Three values and no more: "applied" advanced the version,
    // "refused" reached the binder and was turned down, "invalid" never got that far. They
    // are separate because the reaction differs -- a refused key is a policy decision, an
    // invalid one is a typo -- and collapsing them would hide which is happening.
    void note_config_attempt(const char* outcome) {
        (void)registry_.add_counter("tinyrpc_admin_config_apply_total",
                                    "POST /admin/config attempts by outcome",
                                    {{"outcome", outcome}}, 1);
    }

    // A POST that is answered 400 before anything is staged or written. Audited for the same
    // reason the binder's refusal is: the operator who typed it needs to find the attempt,
    // and "nothing happened" is exactly the case where an empty audit log looks like the
    // request never arrived.
    HttpResponse refuse_config(const HttpRequest& request, const Caller& caller,
                               std::string message) {
        note_config_attempt(CONFIG_OUTCOME_INVALID);
        audit::Sink sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            sink = audit_sink_;
        }
        if (sink) {
            audit::Record record =
                audit_record(request, caller, "POST /admin/config", "admin.config");
            record.detail = "invalid=" + message;
            record.outcome = ErrorCode::INVALID_ARGUMENT;
            sink(record);
        }
        HttpResponse response;
        response.content_type = "application/json";
        response.status = codes::BAD_REQUEST;
        response.body = "{\"error\":\"" + json_escape(message) + "\"}";
        return response;
    }

    HttpResponse apply_config(const HttpRequest& request, const Caller& caller) {
        HttpResponse response;
        response.content_type = "application/json";
        const Expected<config::JsonValue> parsed = config::JsonParser::parse(request.body);
        if (!parsed.has_value() || !parsed.value().is_object()) {
            return refuse_config(request, caller, "invalid json object");
        }

        std::map<std::string, std::string> staged;
        for (const auto& [fst, snd] : *parsed.value().object_items()) {
            if (is_read_only_key(fst)) {
                return refuse_config(request, caller, "read only key: " + fst);
            }
            if (!is_allowed_key(fst)) {
                return refuse_config(request, caller, "unknown key: " + fst);
            }
            if (const Expected<void> valid = validate_value(fst, snd); !valid.has_value()) {
                return refuse_config(request, caller,
                                     "invalid value for " + fst + ": " +
                                         std::string(tinyrpc::to_string(valid.error())));
            }
            staged[fst] = normalize_value(snd);
        }

        // The binder decides before anything is written. A snapshot it refuses must not bump
        // the version: the version counts what the process adopted, not what was attempted.
        std::uint64_t candidate = 0;
        std::shared_ptr<governance::RuntimeConfigBinder> binder;
        audit::Sink refusal_sink;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            candidate = version_ + 1;
            binder = binder_;
            refusal_sink = audit_sink_;
        }
        // Keys the binder does not claim fall through to the applier's adopters, so the older
        // wiring keeps working for the components that have not moved to the binder yet.
        std::map<std::string, std::string> unclaimed = staged;
        std::size_t bound_applied = 0;
        if (binder != nullptr) {
            const governance::RuntimeConfigBinder::Result bound = binder->apply(candidate, staged);
            if (!bound.ok()) {
                const governance::RuntimeConfigBinder::Rejection& rejection =
                    bound.rejections.front();
                if (refusal_sink) {
                    audit::Record record =
                        audit_record(request, caller, "POST /admin/config", "admin.config");
                    record.detail = "refused=" + rejection.key + ": " + rejection.reason;
                    record.outcome = ErrorCode::INVALID_ARGUMENT;
                    refusal_sink(record);
                }
                note_config_attempt(CONFIG_OUTCOME_REFUSED);
                response.status = codes::BAD_REQUEST;
                response.body = "{\"error\":\"config refused\",\"key\":\"" +
                                json_escape(rejection.key) + "\",\"reason\":\"" +
                                json_escape(rejection.reason) +
                                "\",\"version\":" + std::to_string(candidate - 1) + "}";
                return response;
            }
            bound_applied = bound.applied;
            unclaimed.clear();
            for (const std::string& key : bound.unadopted) {
                const auto iterator = staged.find(key);
                if (iterator != staged.end()) {
                    unclaimed.emplace(*iterator);
                }
            }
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
            adopted = applier->apply(version, unclaimed);
        }
        if (callback) {
            callback(version, snapshot);
        }
        if (sink) {
            audit::Record record =
                audit_record(request, caller, "POST /admin/config", "admin.config");
            record.detail =
                "before=" + render_object(before_values) + " after=" + render_object(staged);
            // The version this record describes is the one the request produced, not whatever is
            // in force by the time the line is written: two config posts racing would otherwise
            // both be filed under the later version.
            record.config_version = std::to_string(version);
            record.outcome = ErrorCode::OK;
            sink(record);
        }

        note_config_attempt(CONFIG_OUTCOME_APPLIED);
        publish_config_metrics();
        response.body = "{\"version\":" + std::to_string(version) +
                        ",\"applied\":" + std::to_string(staged.size()) +
                        ",\"adopted\":" + std::to_string(bound_applied + adopted.adopted) +
                        ",\"unadopted\":[" + render_names(adopted.unadopted) + "]}";
        return response;
    }

    ::tinyrpc::net::internal::IoDriverHolder driver_holder_;
    HttpServer http_;
    metrics::Registry& registry_;
    AdminServerOptions options_;
    // The identity table in force. Swapped whole on a rotation so a request that started with
    // one table finishes against it; guarded by mutex_, and null only before the constructor
    // body has run.
    std::shared_ptr<const std::vector<AdminIdentity>> identities_;
    // The live verdict behind /ready; separate from options_ because set_readiness() may
    // replace it at any time.
    std::function<bool()> readiness_;
    std::function<void(metrics::Registry&)> refresher_;
    // Failed credential attempts and the throttle they are charged against. Mutable state read
    // and written on whichever connection thread answered the request, which is why it carries
    // its own lock rather than reading options_ or the identity table.
    internal::AuthThrottle auth_throttle_;
    std::atomic<std::uint64_t> auth_failures_{0};
    std::atomic<std::uint64_t> auth_throttled_{0};
    // Credentials that matched but were outside their window. Kept apart from the two above
    // because a wrong secret and a right secret presented at the wrong time are different
    // incidents: the first is an attack or a stale client, the second is always a rotation.
    std::atomic<std::uint64_t> auth_expired_{0};
    // Mutations that looked like a page rather than a client. Not folded into the counters above:
    // those count credentials and their timing, this counts the shape of the request.
    std::atomic<std::uint64_t> csrf_rejected_{0};

    mutable std::mutex mutex_;
    std::map<std::string, std::string> config_;
    std::uint64_t version_ = 0;
    ChangeCallback on_change_;
    std::shared_ptr<governance::ConfigApplier> applier_;
    std::shared_ptr<governance::RuntimeConfigBinder> binder_;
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
