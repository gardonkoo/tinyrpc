#ifndef TINYRPC_REGISTRY_REGISTRY_HPP
#define TINYRPC_REGISTRY_REGISTRY_HPP

// <sys/stat.h> is portable, the names it declares are not: POSIX spells them
// `struct stat` and `::stat`, while the Windows CRT only offers those as aliases of
// `struct _stat64` and `_stat64`. Reading the alias is also the wrong breadth there,
// because `_stat` reports a file over 2 GiB as EOVERFLOW rather than a size. stat_path()
// below is the one place that differs; the rest of this header is portable.
#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "tinyrpc/config/ini.hpp"
#include "tinyrpc/config/json.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/async_resolver.hpp"
#include "tinyrpc/net/resolver.hpp"
#include "tinyrpc/net/socket.hpp"

namespace tinyrpc::registry {

namespace registry_internal {

#if defined(_WIN32) && !defined(__CYGWIN__)
using StatBuffer = struct ::_stat64;
inline int stat_path(const char* path, StatBuffer* info) noexcept {
    return ::_stat64(path, info);
}
#else
using StatBuffer = struct stat;
inline int stat_path(const char* path, StatBuffer* info) noexcept {
    return ::stat(path, info);
}
#endif

}  // namespace registry_internal

// One node as a registry describes it. The fields are exactly the arguments of
// RpcClient::add_node, so a registry adds no vocabulary a client does not already
// speak -- and host is allowed to be a name, which is why the client resolves it.
struct BackendNodeSpec {
    std::string name;
    std::string host;
    std::uint16_t port = 0;
    std::uint32_t weight = 1;
    // Empty means the row declares no zone. A strategy never treats such a node as the
    // client's own, which is what keeps a table written before zones existed from
    // claiming to be local to everyone.
    std::string zone;
};

// What changed between two snapshots. `changed` carries the placement attributes -- weight
// and zone -- on purpose: a changed host is a different endpoint, so it arrives as removed
// plus added rather than as a mutation of a node whose pool is bound to the old address.
struct RegistryDelta {
    std::vector<BackendNodeSpec> added;
    std::vector<std::string> removed;
    std::vector<BackendNodeSpec> changed;

    bool empty() const noexcept { return added.empty() && removed.empty() && changed.empty(); }
};

using OnDelta = std::function<void(const RegistryDelta&)>;

// The handle a watcher holds. It is RAII and move-only: dropping it stops delivery, and
// a registry is then left with no callback to call. That is what makes "the client was
// destroyed in the middle of a deploy" a non-event.
class Subscription {
public:
    Subscription() = default;

    explicit Subscription(std::function<void()> stop) : stop_(std::move(stop)) {}

    ~Subscription() { reset(); }

    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;

    Subscription(Subscription&& other) noexcept : stop_(std::move(other.stop_)) {
        other.stop_ = nullptr;
    }

    Subscription& operator=(Subscription&& other) noexcept {
        if (this != &other) {
            reset();
            stop_ = std::move(other.stop_);
            other.stop_ = nullptr;
        }
        return *this;
    }

    void reset() {
        if (stop_) {
            // Moved out first: unsubscribe() may run code that destroys this handle.
            std::function<void()> stop = std::move(stop_);
            stop_ = nullptr;
            stop();
        }
    }

    bool active() const noexcept { return static_cast<bool>(stop_); }

private:
    std::function<void()> stop_;
};

// A client side input, not a server side protocol: a registry decides which nodes a
// client should have, the client still owns their health. Two implementations ship in
// the core (a fixed list and a watched file); an etcd or Consul adapter belongs outside
// it, because the core library carries no third party runtime dependency.
class Registry {
public:
    virtual ~Registry() = default;

    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    Registry() = default;

    // The table as it is now. A call to this may do IO, so it is a control-plane call:
    // never on a reactor thread.
    virtual Expected<std::vector<BackendNodeSpec>> snapshot() const = 0;

    // Subscribes to changes. Deltas are delivered on the registry's own thread, so a
    // callback may only hand the delta to a bounded queue -- it must not call into a
    // client, a balancer or a reactor.
    virtual Expected<Subscription> watch(OnDelta on_delta) = 0;
};

// A fixed table: the INI list a deployment already has, exposed through the same seam so
// a client does not branch on which kind of discovery it was given.
class StaticRegistry final : public Registry {
public:
    explicit StaticRegistry(std::vector<BackendNodeSpec> nodes) : nodes_(std::move(nodes)) {}

    Expected<std::vector<BackendNodeSpec>> snapshot() const override { return nodes_; }

    // Nothing can change, so the handle is inert rather than an error: a client that
    // subscribes unconditionally still works.
    Expected<Subscription> watch(OnDelta /*on_delta*/) override { return Subscription{}; }

private:
    std::vector<BackendNodeSpec> nodes_;
};

inline const BackendNodeSpec* find_spec_by_name(const std::vector<BackendNodeSpec>& specs,
                                                std::string_view name) {
    for (const BackendNodeSpec& spec : specs) {
        if (spec.name == name) {
            return &spec;
        }
    }
    return nullptr;
}

inline bool same_specs(const std::vector<BackendNodeSpec>& left,
                       const std::vector<BackendNodeSpec>& right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index].name != right[index].name || left[index].host != right[index].host ||
            left[index].port != right[index].port || left[index].weight != right[index].weight ||
            left[index].zone != right[index].zone) {
            return false;
        }
    }
    return true;
}

// `previous` is null for the first snapshot, which is all added: there was no table
// before, so nothing can be removed or changed. Shared by every registry, so two
// implementations cannot disagree about what "the table changed" means.
inline RegistryDelta diff_specs(const std::vector<BackendNodeSpec>* previous,
                                const std::vector<BackendNodeSpec>& current) {
    RegistryDelta delta;
    for (const BackendNodeSpec& spec : current) {
        const BackendNodeSpec* old =
            previous == nullptr ? nullptr : find_spec_by_name(*previous, spec.name);
        if (old == nullptr) {
            delta.added.push_back(spec);
            continue;
        }
        // A moved endpoint is a different node: its pool is bound to the old address,
        // so the pair is what changes, not a field of the entry.
        if (old->host != spec.host || old->port != spec.port) {
            delta.removed.push_back(old->name);
            delta.added.push_back(spec);
            continue;
        }
        // Weight and zone are placement attributes: the node keeps its pool and the
        // channels already on it, so a change to either is applied to the node in place.
        if (old->weight != spec.weight || old->zone != spec.zone) {
            delta.changed.push_back(spec);
        }
    }
    if (previous != nullptr) {
        for (const BackendNodeSpec& spec : *previous) {
            if (find_spec_by_name(current, spec.name) == nullptr) {
                delta.removed.push_back(spec.name);
            }
        }
    }
    return delta;
}

// A registry file that is re-read when its contents change, so a deploy edits a file
// and the clients follow. Two shapes are accepted, picked by the first non-blank byte:
//
//   {"nodes": [{"name": "alpha", "host": "svc-a", "port": 9000, "weight": 1,
//               "zone": "eu-west"}]}
//
//   [node.alpha]
//   host = svc-a
//   port = 9000
//   weight = 1
//   zone = eu-west
//
// weight and zone are optional in both shapes. A row without a zone declares none, and an
// undeclared zone is never the client's own; a row without a weight gets 1.
//
// Changes are found by comparing the parsed table with the last one, not by watching
// mtime: a file rewritten twice inside one second has the same mtime at one-second
// granularity, and the second write is the one that matters during a deploy.
class FileRegistry final : public Registry {
public:
    static Expected<std::shared_ptr<FileRegistry>> open(
        std::string path, std::uint32_t poll_ms = REGISTRY_FILE_POLL_MS) {
        if (path.empty() || poll_ms == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        // The file is parsed once here so a malformed one is refused at construction
        // instead of silently watching a table nobody can read.
        auto registry = std::shared_ptr<FileRegistry>(new FileRegistry(std::move(path), poll_ms));
        const Expected<std::vector<BackendNodeSpec>> loaded = registry->load();
        if (!loaded) {
            return loaded.error();
        }
        // The first poll diffs against this, not against "nothing": whatever snapshot()
        // returns at subscription time must not come back as a burst of `added` deltas a
        // second later.
        registry->last_ = loaded.value();
        registry->primed_ = true;
        return registry;
    }

    ~FileRegistry() override {
        {
            std::lock_guard<std::mutex> lock(poll_mutex_);
            stop_ = true;
        }
        poll_cv_.notify_all();
        if (poller_.joinable()) {
            poller_.join();
        }
    }

    FileRegistry(const FileRegistry&) = delete;
    FileRegistry& operator=(const FileRegistry&) = delete;

    Expected<std::vector<BackendNodeSpec>> snapshot() const override { return load(); }

    Expected<Subscription> watch(OnDelta on_delta) override {
        if (!on_delta) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            id = ++state_->next_id;
            state_->callbacks.emplace(id, std::move(on_delta));
        }
        start_poller();
        std::shared_ptr<State> state = state_;
        return Subscription([state, id] { state->unsubscribe(id); });
    }

    // Parses one document. Exposed because a caller that keeps its table in a different
    // place (a config server, a test fixture) should be able to reuse the format.
    static Expected<std::vector<BackendNodeSpec>> parse(std::string_view text) {
        if (text.size() > REGISTRY_MAX_FILE_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::size_t first = 0;
        while (first < text.size() && (text[first] == ' ' || text[first] == '\t' ||
                                       text[first] == '\n' || text[first] == '\r')) {
            ++first;
        }
        if (first == text.size()) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        if (text[first] == '{') {
            return parse_json(text);
        }
        return parse_ini(text);
    }

private:
    FileRegistry(std::string path, std::uint32_t poll_ms)
        : path_(std::move(path)), poll_ms_(poll_ms), state_(std::make_shared<State>()) {}

    struct State {
        std::mutex mutex;
        std::map<std::uint64_t, OnDelta> callbacks;
        std::uint64_t next_id = 0;

        void unsubscribe(std::uint64_t id) {
            std::lock_guard<std::mutex> lock(mutex);
            callbacks.erase(id);
        }
    };

    static Expected<std::vector<BackendNodeSpec>> parse_json(std::string_view text) {
        const Expected<config::JsonValue> document = config::JsonParser::parse(text);
        if (!document) {
            return document.error();
        }
        const config::JsonValue* nodes = document.value().find("nodes");
        if (nodes == nullptr || !nodes->is_array()) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        if (nodes->size() > REGISTRY_MAX_NODES) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::vector<BackendNodeSpec> specs;
        specs.reserve(nodes->size());
        for (std::size_t index = 0; index < nodes->size(); ++index) {
            const config::JsonValue* entry = nodes->at(index);
            if (entry == nullptr || !entry->is_object()) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            Expected<BackendNodeSpec> spec = parse_fields(
                [entry](std::string_view key) {
                    const config::JsonValue* found = entry->find(key);
                    return found == nullptr ? std::string_view{}
                                            : found->as_string().value_or(std::string_view{});
                },
                [entry](std::string_view key) -> Expected<std::int64_t> {
                    const config::JsonValue* found = entry->find(key);
                    if (found == nullptr) {
                        return ErrorCode::CONFIG_KEY_NOT_FOUND;
                    }
                    return found->as_int();
                });
            if (!spec) {
                return spec.error();
            }
            specs.push_back(std::move(spec.value()));
        }
        return specs;
    }

    static Expected<std::vector<BackendNodeSpec>> parse_ini(std::string_view text) {
        const Expected<config::IniDocument> document = config::IniDocument::parse(text);
        if (!document) {
            return document.error();
        }
        const std::vector<std::string> names = document.value().section_names();
        std::vector<BackendNodeSpec> specs;
        for (const std::string& section : names) {
            constexpr std::string_view kPrefix = "node.";
            if (section.size() <= kPrefix.size() ||
                section.compare(0, kPrefix.size(), kPrefix) != 0) {
                return ErrorCode::CONFIG_PARSE_ERROR;
            }
            const std::string name = section.substr(kPrefix.size());
            const config::IniDocument& ini = document.value();
            Expected<BackendNodeSpec> spec = parse_fields(
                [&ini, &section](std::string_view key) {
                    return ini.get(section, key).value_or(std::string_view{});
                },
                [&ini, &section](std::string_view key) -> Expected<std::int64_t> {
                    return ini.get_int(section, key);
                });
            if (!spec) {
                return spec.error();
            }
            spec.value().name = name;
            specs.push_back(std::move(spec.value()));
            if (specs.size() > REGISTRY_MAX_NODES) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
        }
        if (specs.empty()) {
            return ErrorCode::NOT_FOUND;
        }
        return specs;
    }

    // Shared field rules for both shapes. A node without a host or a port is not a node:
    // refusing it here keeps the client from discovering a table it cannot dial.
    template <typename StringField, typename IntField>
    static Expected<BackendNodeSpec> parse_fields(StringField string_field, IntField int_field) {
        BackendNodeSpec spec;
        spec.name = std::string(string_field("name"));
        spec.host = std::string(string_field("host"));
        if (spec.host.empty() || spec.name.size() > RPC_MAX_SERVICE_NAME_LENGTH) {
            return ErrorCode::CONFIG_PARSE_ERROR;
        }
        const Expected<std::int64_t> port = int_field("port");
        if (!port) {
            return port.error();
        }
        if (port.value() <= 0 || port.value() > 65535) {
            return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
        }
        spec.port = static_cast<std::uint16_t>(port.value());
        const Expected<std::int64_t> weight = int_field("weight");
        if (weight) {
            if (weight.value() < 0 || weight.value() > 0xFFFF) {
                return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
            }
            spec.weight = weight.value() == 0 ? 1 : static_cast<std::uint32_t>(weight.value());
        } else if (weight.error() != ErrorCode::CONFIG_KEY_NOT_FOUND) {
            return weight.error();
        }
        // Both shapes answer with an empty string for a field they do not have, so one
        // lookup covers "declared" and "not declared".
        spec.zone = std::string(string_field("zone"));
        if (spec.zone.size() > REGISTRY_MAX_ZONE_LENGTH) {
            return ErrorCode::CONFIG_VALUE_OUT_OF_RANGE;
        }
        return spec;
    }

    Expected<std::vector<BackendNodeSpec>> load() const {
        registry_internal::StatBuffer info{};
        if (registry_internal::stat_path(path_.c_str(), &info) != 0) {
            return ErrorCode::NOT_FOUND;
        }
        if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > REGISTRY_MAX_FILE_SIZE) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        std::ifstream file(path_, std::ios::binary);
        if (!file) {
            return ErrorCode::IO_ERROR;
        }
        std::string text;
        text.resize(static_cast<std::size_t>(info.st_size));
        if (text.size() != 0) {
            file.read(text.data(), static_cast<std::streamsize>(text.size()));
            if (!file) {
                return ErrorCode::IO_ERROR;
            }
        }
        return parse(text);
    }

    void start_poller() {
        std::lock_guard<std::mutex> lock(poll_mutex_);
        if (poller_.joinable()) {
            return;
        }
        poller_ = std::thread([this] { poll_loop(); });
    }

    // One thread per registry, started by the first watcher and stopped by the registry's
    // destructor. It only reads the file and posts deltas; it never blocks a subscriber,
    // because a delta is handed to a callback whose contract is to enqueue and return.
    void poll_loop() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(poll_mutex_);
                poll_cv_.wait_for(lock, std::chrono::milliseconds(poll_ms_),
                                  [this] { return stop_; });
                if (stop_) {
                    return;
                }
            }
            Expected<std::vector<BackendNodeSpec>> loaded = load();
            if (!loaded) {
                TINYRPC_LOG_WARN("registry file %s could not be read: %s", path_.c_str(),
                                 to_string(loaded.error()).data());
                continue;
            }
            if (primed_ && same_specs(last_, loaded.value())) {
                continue;
            }
            const RegistryDelta delta = diff_specs(primed_ ? &last_ : nullptr, loaded.value());
            last_ = std::move(loaded.value());
            primed_ = true;
            if (delta.empty()) {
                continue;
            }
            std::vector<OnDelta> callbacks;
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                callbacks.reserve(state_->callbacks.size());
                for (const auto& entry : state_->callbacks) {
                    callbacks.push_back(entry.second);
                }
            }
            for (const OnDelta& callback : callbacks) {
                callback(delta);
            }
        }
    }

    std::string path_;
    std::uint32_t poll_ms_ = REGISTRY_FILE_POLL_MS;
    std::shared_ptr<State> state_;

    // Baseline for the delta comparison. Written once by open() before the poll thread
    // exists, and by that thread afterwards, so it needs no lock of its own.
    std::vector<BackendNodeSpec> last_;
    bool primed_ = false;

    std::mutex poll_mutex_;
    std::condition_variable poll_cv_;
    bool stop_ = false;
    std::thread poller_;
};

// A registry that follows DNS. The source table names services rather than hosts, and this
// layer expands each name into the addresses it resolves to right now, then re-resolves on
// a poll so a replica that moves -- or one that a DNS record adds -- enters and leaves the
// client's pool without a restart.
//
// Three properties are worth stating, because all three are the opposite of a naive
// implementation:
//
//   * The poll thread never calls getaddrinfo. Lookups are handed to an AsyncResolver and
//     their answers are collected on a later tick, so one name whose name server is
//     unreachable cannot hold up the deltas of every other name -- which is what a blocking
//     poll loop does, for as long as the resolver timeout runs.
//   * A name that does not answer today does not lose its node(s). It keeps the last answer
//     it gave for REGISTRY_DNS_MAX_MISSED_POLLS consecutive failures, because a blip in the
//     resolver is not a decision about the deployment, and withdrawing every replica of a
//     service because one lookup timed out makes clients drop their pools mid-deploy.
//   * A name that never resolves contributes nothing and is logged, not rejected: one broken
//     record must not take the rest of the table down with it.
//
// Several addresses behind one name become several nodes (`svc#0`, `svc#1`, ...), each
// carrying the source weight. A name with a single address keeps the plain name, so the
// common case does not grow a suffix nobody asked for.
//
// snapshot() answers the table as of the last poll, which is the same view subscribers have
// been told about, so the two cannot disagree. open() is the only blocking step: the table
// has to exist before the first subscriber arrives.
class DnsRegistry final : public Registry {
public:
    // How a name is turned into addresses. The default asks the cached resolver; a test (or
    // an environment with its own naming authority) may supply one, which is also how the
    // replica numbering is verified without depending on what /etc/hosts happens to say.
    using ResolveFn = std::function<Expected<EndpointSet>(std::string_view, std::uint16_t)>;
    using Clock = std::chrono::steady_clock;

    static Expected<std::shared_ptr<DnsRegistry>> open(std::shared_ptr<Registry> source,
                                                       std::uint32_t poll_ms = REGISTRY_DNS_POLL_MS,
                                                       ResolveFn resolve = nullptr) {
        if (source == nullptr || poll_ms == 0) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        auto registry = std::shared_ptr<DnsRegistry>(
            new DnsRegistry(std::move(source), poll_ms, std::move(resolve)));
        // A source that cannot be read has to fail here rather than become an empty registry
        // that reports every node as removed one poll later.
        Expected<std::vector<BackendNodeSpec>> primed = registry->prime();
        if (!primed.has_value()) {
            return primed.error();
        }
        registry->next_refresh_ = Clock::now() + std::chrono::milliseconds(poll_ms);
        return registry;
    }

    ~DnsRegistry() override {
        {
            std::lock_guard<std::mutex> lock(poll_mutex_);
            stop_ = true;
        }
        poll_cv_.notify_all();
        if (poller_.joinable()) {
            poller_.join();
        }
    }

    DnsRegistry(const DnsRegistry&) = delete;
    DnsRegistry& operator=(const DnsRegistry&) = delete;

    Expected<std::vector<BackendNodeSpec>> snapshot() const override {
        std::lock_guard<std::mutex> lock(published_mutex_);
        return published_;
    }

    Expected<Subscription> watch(OnDelta on_delta) override {
        if (!on_delta) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::uint64_t id = 0;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            id = ++state_->next_id;
            state_->callbacks.emplace(id, std::move(on_delta));
        }
        start_poller();
        std::shared_ptr<State> state = state_;
        return Subscription([state, id] { state->unsubscribe(id); });
    }

    // Names with no address in the published table: never resolved, or failed
    // REGISTRY_DNS_MAX_MISSED_POLLS times in a row. Exposed because "the table shrank" and
    // "DNS is down" look identical from a delta, and an operator deserves the answer.
    std::size_t unresolved_name_count() const noexcept {
        return unresolved_.load(std::memory_order_relaxed);
    }

private:
    DnsRegistry(std::shared_ptr<Registry> source, std::uint32_t poll_ms, ResolveFn resolve)
        : source_(std::move(source)),
          poll_ms_(poll_ms),
          resolve_(std::move(resolve)),
          async_([this](std::string_view host, std::uint16_t port) {
              return resolve_name(host, port);
          }),
          state_(std::make_shared<State>()) {}

    struct State {
        std::mutex mutex;
        std::map<std::uint64_t, OnDelta> callbacks;
        std::uint64_t next_id = 0;

        void unsubscribe(std::uint64_t id) {
            std::lock_guard<std::mutex> lock(mutex);
            callbacks.erase(id);
        }
    };

    // What this layer remembers about one name.
    struct Answer {
        EndpointSet endpoints;
        // Whether the name has ever answered. One that has not does not appear in the table
        // at all, which is the difference between "no news" and "gone".
        bool answered = false;
        // Lookups that came back as an error since the last good answer, counted against
        // REGISTRY_DNS_MAX_MISSED_POLLS.
        std::uint32_t misses = 0;
    };

    static std::string make_key(std::string_view host, std::uint16_t port) {
        std::string key(host);
        key.push_back(':');
        key.append(std::to_string(port));
        return key;
    }

    // The one place a lookup blocks, called from open() before the poll thread exists.
    Expected<std::vector<BackendNodeSpec>> prime() {
        const Expected<std::vector<BackendNodeSpec>> source = source_->snapshot();
        if (!source.has_value()) {
            return source.error();
        }
        for (const BackendNodeSpec& spec : source.value()) {
            if (can_dial(spec.host, spec.port)) {
                continue;
            }
            const std::string key = make_key(spec.host, spec.port);
            if (answers_.count(key) != 0) {
                continue;
            }
            Answer slot;
            const Expected<EndpointSet> resolved = resolve_name(spec.host, spec.port);
            if (resolved.has_value()) {
                slot.endpoints = resolved.value();
                slot.answered = true;
            } else {
                TINYRPC_LOG_WARN("registry name %s:%u did not resolve: %s", spec.host.c_str(),
                                 spec.port, to_string(resolved.error()).data());
            }
            answers_.emplace(key, std::move(slot));
        }
        std::vector<BackendNodeSpec> table = build(source.value());
        {
            std::lock_guard<std::mutex> lock(published_mutex_);
            published_ = table;
        }
        return table;
    }

    // The source table with every name replaced by the addresses this layer remembers for
    // it. Literal hosts pass through unchanged: a deployment that pinned an address should
    // not pay a lookup for it.
    std::vector<BackendNodeSpec> build(const std::vector<BackendNodeSpec>& source) const {
        std::vector<BackendNodeSpec> expanded;
        std::size_t unresolved = 0;
        for (const BackendNodeSpec& spec : source) {
            if (can_dial(spec.host, spec.port)) {
                expanded.push_back(spec);
                continue;
            }
            const auto found = answers_.find(make_key(spec.host, spec.port));
            if (found == answers_.end() || !found->second.answered ||
                found->second.misses >= REGISTRY_DNS_MAX_MISSED_POLLS) {
                ++unresolved;
                continue;
            }
            std::size_t usable = 0;
            for (const Endpoint& endpoint : found->second.endpoints) {
                if (can_dial(endpoint.address, endpoint.port)) {
                    ++usable;
                }
            }
            if (usable == 0) {
                // A name whose every answer is an address this socket layer cannot dial is
                // as good as unresolved: a node nobody can connect to would take a turn in
                // the balancer and fail the call that landed on it.
                ++unresolved;
                continue;
            }
            std::size_t index = 0;
            for (const Endpoint& endpoint : found->second.endpoints) {
                if (!can_dial(endpoint.address, endpoint.port)) {
                    continue;
                }
                if (expanded.size() >= REGISTRY_MAX_NODES) {
                    TINYRPC_LOG_WARN("registry expanded past %zu node(s), dropping the rest",
                                     REGISTRY_MAX_NODES);
                    break;
                }
                BackendNodeSpec node = spec;
                node.host = endpoint.address;
                if (usable > 1) {
                    node.name = spec.name + "#" + std::to_string(index);
                }
                ++index;
                expanded.push_back(std::move(node));
            }
        }
        unresolved_.store(unresolved, std::memory_order_relaxed);
        return expanded;
    }

    Expected<EndpointSet> resolve_name(std::string_view host, std::uint16_t port) const {
        if (resolve_ != nullptr) {
            return resolve_(host, port);
        }
        return resolver_.resolve(host, port);
    }

    void start_poller() {
        std::lock_guard<std::mutex> lock(poll_mutex_);
        if (poller_.joinable()) {
            return;
        }
        poller_ = std::thread([this] { poll_loop(); });
    }

    // One thread per registry, started by the first watcher and stopped by the registry's
    // destructor. It reads the source table, drains whatever the resolver finished and posts
    // deltas; it never blocks a subscriber, because a delta is handed to a callback whose
    // contract is to enqueue and return.
    void poll_loop() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(poll_mutex_);
                poll_cv_.wait_for(lock, std::chrono::milliseconds(poll_ms_),
                                  [this] { return stop_; });
                if (stop_) {
                    return;
                }
            }
            // Answers first: publishing before looking at what finished would report the
            // previous cycle's table one cycle late.
            apply_answers();
            const Expected<std::vector<BackendNodeSpec>> source = source_->snapshot();
            if (!source.has_value()) {
                TINYRPC_LOG_WARN("registry source could not be read: %s",
                                 to_string(source.error()).data());
                continue;
            }
            submit_due_lookups(source.value());
            publish(source.value());
        }
    }

    // Folds the answers that arrived into what this layer remembers, and counts the ones that
    // came back as an error against the window a name is allowed to miss.
    void apply_answers() {
        const std::vector<ResolutionResult> answers = async_.drain();
        for (const ResolutionResult& answer : answers) {
            const std::string key = make_key(answer.host, answer.port);
            in_flight_.erase(key);
            Answer& slot = answers_[key];
            if (answer.endpoints.has_value()) {
                slot.endpoints = answer.endpoints.value();
                slot.answered = true;
                if (slot.misses != 0) {
                    TINYRPC_LOG_INFO("registry name %s:%u answers again after %u missed poll(s)",
                                     answer.host.c_str(), answer.port, slot.misses);
                    slot.misses = 0;
                }
                continue;
            }
            ++slot.misses;
            if (slot.misses == REGISTRY_DNS_MAX_MISSED_POLLS) {
                TINYRPC_LOG_WARN(
                    "registry name %s:%u has not answered for %u poll(s), dropping its node(s): "
                    "%s",
                    answer.host.c_str(), answer.port, slot.misses,
                    to_string(answer.endpoints.error()).data());
            }
        }
    }

    // Starts a refresh cycle when one is due. A name whose previous lookup has not come back
    // is left alone rather than asked again: a resolver that is not answering does not need a
    // second copy of the same question queued in front of it.
    void submit_due_lookups(const std::vector<BackendNodeSpec>& source) {
        const Clock::time_point now = Clock::now();
        if (now < next_refresh_) {
            return;
        }
        next_refresh_ = now + std::chrono::milliseconds(poll_ms_);
        for (const BackendNodeSpec& spec : source) {
            if (can_dial(spec.host, spec.port)) {
                continue;
            }
            const std::string key = make_key(spec.host, spec.port);
            if (in_flight_.count(key) != 0) {
                continue;
            }
            if (!async_.submit(spec.host, spec.port)) {
                TINYRPC_LOG_WARN("resolution queue is full, postponing %s:%u", spec.host.c_str(),
                                 spec.port);
                return;
            }
            in_flight_.insert(key);
        }
    }

    // Rebuilds the table and tells the subscribers what moved. The comparison is against the
    // last published table rather than against a per-answer flag, so an answer that changes
    // nothing costs a diff and no delta, and an answer that changes something is reported no
    // matter which of the two paths produced it.
    void publish(const std::vector<BackendNodeSpec>& source) {
        std::vector<BackendNodeSpec> table = build(source);
        RegistryDelta delta;
        {
            std::lock_guard<std::mutex> lock(published_mutex_);
            delta = diff_specs(&published_, table);
            published_ = std::move(table);
        }
        if (delta.empty()) {
            return;
        }
        // Copied out before the callbacks run: one of them may re-enter snapshot(), and a
        // callback that unsubscribes must not leave this loop holding the map's iterator.
        std::vector<OnDelta> callbacks;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            callbacks.reserve(state_->callbacks.size());
            for (const auto& entry : state_->callbacks) {
                callbacks.push_back(entry.second);
            }
        }
        for (const OnDelta& callback : callbacks) {
            callback(delta);
        }
    }

    std::shared_ptr<Registry> source_;
    std::uint32_t poll_ms_ = REGISTRY_DNS_POLL_MS;
    ResolveFn resolve_;
    // Only open() and the poller touch the members below, and open() does so before the poll
    // thread exists. The exception is the published table, which any thread may read.
    mutable Resolver resolver_;
    AsyncResolver async_;
    std::shared_ptr<State> state_;
    mutable std::mutex published_mutex_;
    mutable std::vector<BackendNodeSpec> published_;
    std::map<std::string, Answer> answers_;
    // Names whose previous lookup has not come back yet.
    std::set<std::string> in_flight_;
    Clock::time_point next_refresh_{};
    mutable std::atomic<std::size_t> unresolved_{0};

    std::mutex poll_mutex_;
    std::condition_variable poll_cv_;
    bool stop_ = false;
    std::thread poller_;
};

}  // namespace tinyrpc::registry

#endif  // TINYRPC_REGISTRY_REGISTRY_HPP
