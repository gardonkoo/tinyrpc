#ifndef TINYRPC_RPC_INTERCEPTOR_HPP
#define TINYRPC_RPC_INTERCEPTOR_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tinyrpc/audit/audit_log.hpp"
#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/metrics/registry.hpp"
#include "tinyrpc/rpc/peer_metadata.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/constant_time.hpp"

namespace tinyrpc::rpc {

// A completion hook observes the call's final outcome once. It must not change the
// outcome; exceptions thrown by a hook are logged and isolated by run_completion_hooks.
using CompletionHook = std::function<void(const Expected<Buffer>&)>;

// Runs hooks after the outcome is fixed. The vector is consumed before any hook runs,
// so every hook is called at most once even when one of them throws.
inline void run_completion_hooks(std::vector<CompletionHook> hooks,
                                 const Expected<Buffer>& outcome) {
    for (CompletionHook& hook : hooks) {
        if (!hook) {
            continue;
        }
        try {
            hook(outcome);
        } catch (const std::exception& error) {
            TINYRPC_LOG_ERROR("interceptor completion hook threw: %s", error.what());
        } catch (...) {
            TINYRPC_LOG_ERROR("interceptor completion hook threw: unknown exception");
        }
    }
}

class InterceptorChain;

// Per call state a link may read and change. The same struct serves both sides of a
// connection: a server fills in service, method, request and the peer's metadata, a
// client fills in the first and last and lets its links add what they need. `metadata`
// is a copy owned by the call, so a link that adds a tag cannot reach into a handler's
// view of what the peer actually sent.
struct CallContext {
    CallContext(std::string_view service_name, std::string_view method_name,
                codec::FrameMetadata& call_metadata, BufferView request_bytes,
                const PeerMetadata* peer_headers = nullptr, ReplyMetadata* reply_headers = nullptr)
        : service(service_name),
          method(method_name),
          metadata(call_metadata),
          request(request_bytes),
          peer_headers_(peer_headers),
          reply_headers_(reply_headers) {}

    std::string_view service;
    std::string_view method;
    codec::FrameMetadata& metadata;
    BufferView request;
    std::uint64_t connection_id = 0;
    std::uint64_t request_id = 0;
    // The peer the connection came from, as the accept path recorded it, empty when the
    // call did not arrive over a socket a peer address is known for. A link that limits
    // by address reads this; it is never written by a link, because a caller must not be
    // able to name itself as somebody else's neighbour.
    std::string_view peer;
    // Per call scratch space that never travels: an identity a link resolved, a
    // decision a later link reads. Keys and values are short by construction; a link
    // that needs more than a line belongs in the metadata or in the payload.
    std::map<std::string, std::string> attributes;
    // The wait this call suggests before the caller tries again, in milliseconds. Written by a
    // link that sheds on capacity -- the method quota is the shipped one -- and read by the
    // server when it answers: a caller's own backoff cannot know when a spent bucket refills,
    // and on the native path the reply's metadata block is the only place that can travel.
    // Zero means no opinion, which is what every other refusal has.
    std::uint32_t retry_hint_ms = 0;

    // The headers the transport carried, for the transports that carry any: a gRPC call over
    // HTTP/2 has them, a native frame does not. The empty case is a real object rather than a
    // null pointer, so a link does not have to know which transport delivered the call before
    // it can read a tracing id.
    const PeerMetadata& peer_metadata() const noexcept {
        return peer_headers_ != nullptr ? *peer_headers_ : PeerMetadata::none();
    }

    // Where the call may put headers of its own that travel back to the peer: a reply id, the
    // shard that answered. Null when the transport has no header block -- the native frame
    // path -- which is the one case a link has to test before writing.
    ReplyMetadata* reply_metadata() const noexcept { return reply_headers_; }

    // Registers a callback for the final outcome. Sync chains run it before invoke()
    // returns; deferred chains transfer it to the caller with take_completion_hooks().
    void on_complete(CompletionHook hook) { completion_hooks_.push_back(std::move(hook)); }

    // True while InterceptorChain::invoke_deferred() is running links for a call whose
    // completion hooks will run at the terminal state later. A link that takes a resource
    // on admission must hold it until that hook runs instead of releasing it when next()
    // returns.
    bool deferred_completion() const noexcept { return deferred_completion_; }

    // Transfers ownership of the registered hooks and leaves the context empty, so a
    // terminal path can run them exactly once.
    std::vector<CompletionHook> take_completion_hooks() {
        std::vector<CompletionHook> hooks;
        hooks.swap(completion_hooks_);
        return hooks;
    }

    void run_completion(const Expected<Buffer>& outcome) {
        run_completion_hooks(take_completion_hooks(), outcome);
    }

private:
    friend class InterceptorChain;

    void set_deferred_completion(bool deferred) noexcept { deferred_completion_ = deferred; }

    bool deferred_completion_ = false;
    std::vector<CompletionHook> completion_hooks_;
    const PeerMetadata* peer_headers_ = nullptr;
    ReplyMetadata* reply_headers_ = nullptr;
};

namespace internal {

// The thread-local slot behind current_call(): one object per thread, shared by every
// translation unit that includes this header, because a function-local thread_local in an
// inline function has exactly that linkage.
inline const CallContext*& running_call_slot() noexcept {
    thread_local const CallContext* running = nullptr;
    return running;
}

}  // namespace internal

// The call the current thread is running, or nullptr outside one.
//
// A handler answers from `(method, request bytes)` and nothing else -- the signature every
// service in this tree is written against -- so a handler that needs something the chain
// knows about the call (the peer's headers, where its own reply headers go) has no parameter
// to read it from. Changing that signature would rewrite every service to solve a problem
// only the transports that carry metadata have, so the chain publishes the call it is running
// here for as long as it runs it.
//
// Set while the terminal handler runs and inside every link; null for work the chain has
// deferred (an asynchronous service's handler runs after `invoke_deferred` has returned), and
// for anything on another thread. A pointer rather than a reference, so "there is no call"
// is spelled by the null check.
inline const CallContext* current_call() noexcept {
    // Defined below, where the scope that writes it lives; the slot has to be one object
    // shared by both, and a function-local thread_local in an inline function is exactly that
    // across every translation unit.
    return internal::running_call_slot();
}

// Publishes one call for the length of a scope, on the thread that runs it. Restores the
// previous value rather than clearing, so a link that calls another server -- a chain inside a
// chain -- leaves the outer call readable when its own has finished.
class CurrentCallScope {
public:
    explicit CurrentCallScope(const CallContext& call) noexcept
        : previous_(internal::running_call_slot()) {
        internal::running_call_slot() = &call;
    }

    ~CurrentCallScope() { internal::running_call_slot() = previous_; }

    CurrentCallScope(const CurrentCallScope&) = delete;
    CurrentCallScope& operator=(const CurrentCallScope&) = delete;
    CurrentCallScope(CurrentCallScope&&) = delete;
    CurrentCallScope& operator=(CurrentCallScope&&) = delete;

private:
    const CallContext* previous_;
};

// The Next a link calls: the rest of the chain, or the handler when a link is the last one.

using Next = std::function<Expected<Buffer>()>;

// A link either calls `next` and passes the outcome through, or answers without calling
// it. It may edit the metadata or the attributes before handing over, and it may answer
// after `next` returns, which is how a link observes an outcome.
using Interceptor = std::function<Expected<Buffer>(CallContext&, const Next&)>;

// A link plus the slot it fills. Two parties filling the same slot is a configuration
// mistake rather than an ordering choice: two peer buckets each see half the traffic and
// shed at twice the intended rate. The name is what lets the server tell "the caller
// already wired this" from "the caller wired something of its own", which a bare
// std::function cannot express.
struct InterceptorLink {
    // Reserved names live next to the factories that fill them. Empty means the caller
    // wrote this link by hand: there is no slot to collide with.
    std::string name;
    Interceptor link;
    // Whether this link may see or replace the handler's reply. Admission links refuse or
    // pass through and never touch the payload, which is what lets the server keep serving an
    // in-place handler into the connection's scratch buffer: it can hand the chain an empty
    // reply and the scratch survives to the next request. Conservative by default, because a
    // link that does rewrite the reply and is mistaken for one that does not would hand the
    // peer bytes the link meant to change.
    bool rewrites_payload = true;

    // A link handed to add(Interceptor) keeps working; the name is dropped with the
    // wrapper, and so is the duplicate check, which is why wiring goes through add().
    operator Interceptor() const { return link; }
};

// Order is the order links are added: the first added runs outermost, so an auth link
// added first refuses before a rate limit link spends a slot on the call.
class InterceptorChain {
public:
    // A bare link says nothing about what it does with the reply, so it is taken to be able
    // to replace it.
    void add(Interceptor link) {
        links_.push_back(std::move(link));
        rewrites_payload_ = true;
    }

    // Adds a link under its slot name, which is what has() answers about afterwards.
    void add(InterceptorLink link) {
        names_.push_back(std::move(link.name));
        links_.push_back(std::move(link.link));
        rewrites_payload_ = rewrites_payload_ || link.rewrites_payload;
    }

    // Whether any link may replace the handler's reply. False means every link only admits,
    // so the server can keep writing an in-place handler's reply into the connection's scratch
    // rather than a fresh buffer per call.
    bool rewrites_payload() const noexcept { return rewrites_payload_; }

    // Whether a link already fills this slot. Used by the server to refuse wiring a second
    // limiter into a chain that already carries one.
    bool has(std::string_view name) const {
        if (name.empty()) {
            return false;
        }
        for (const std::string& filled : names_) {
            if (filled == name) {
                return true;
            }
        }
        return false;
    }

    bool empty() const noexcept { return links_.empty(); }

    std::size_t size() const noexcept { return links_.size(); }

    // Runs the chain around `tail` and runs any completion hooks before returning. A
    // link exception still lets already-registered hooks see INTERNAL_ERROR before the
    // exception continues to the caller. Templated rather than taking a Next so a call on
    // an empty chain — the default everywhere — allocates nothing: the one std::function
    // per level exists only when there is at least one link to hand it to.
    template <typename Tail>
    Expected<Buffer> invoke(CallContext& context, Tail&& tail) const {
        // The handler is about to run on this thread, and it has no parameter to be told so:
        // this is where current_call() starts answering.
        const CurrentCallScope running(context);
        const auto call_chain = [&]() -> Expected<Buffer> {
            if (links_.empty()) {
                return std::forward<Tail>(tail)();
            }
            const Next terminal = std::forward<Tail>(tail);
            return run(0, context, terminal);
        };
        try {
            Expected<Buffer> outcome = call_chain();
            context.run_completion(outcome);
            return outcome;
        } catch (...) {
            const Expected<Buffer> failed(ErrorCode::INTERNAL_ERROR);
            context.run_completion(failed);
            throw;
        }
    }

    // Runs the chain for admission and leaves completion hooks in the context for the
    // caller to transfer and invoke at the real terminal state. Links see the deferred
    // marker while the chain runs, and the marker is restored however the chain exits.
    template <typename Tail>
    Expected<Buffer> invoke_deferred(CallContext& context, Tail&& tail) const {
        // Published for the admission pass only: the handler an asynchronous service runs
        // later does so after this returns, on whichever worker took the work, and
        // current_call() is honestly null there. Whatever such a handler needs from the call
        // is the admission links' job to copy.
        const CurrentCallScope running(context);
        const bool previous = context.deferred_completion();
        context.set_deferred_completion(true);
        try {
            if (links_.empty()) {
                Expected<Buffer> outcome = std::forward<Tail>(tail)();
                context.set_deferred_completion(previous);
                return outcome;
            }
            const Next terminal = std::forward<Tail>(tail);
            Expected<Buffer> outcome = run(0, context, terminal);
            context.set_deferred_completion(previous);
            return outcome;
        } catch (...) {
            context.set_deferred_completion(previous);
            throw;
        }
    }

private:
    Expected<Buffer> run(std::size_t index, CallContext& context, const Next& terminal) const {
        if (index >= links_.size()) {
            return terminal();
        }
        const Next rest = [this, index, &context, &terminal]() {
            return run(index + 1, context, terminal);
        };
        return links_[index](context, rest);
    }

    std::vector<Interceptor> links_;
    // The slot names filled so far, in addition order. A link added as a bare Interceptor
    // contributes nothing here: it fills no slot, so nothing can collide with it.
    std::vector<std::string> names_;
    // Starts false in the sense that matters: an empty chain and a chain of admission links
    // both leave the reply to the handler.
    bool rewrites_payload_ = false;
};

// One credential this server accepts and the name it resolves to. The name is what ends
// up in an audit line, so it should be a stable caller name rather than an index.
struct Credential {
    std::string token;
    std::string identity;
};

struct AuthOptions {
    std::vector<Credential> credentials;
    // A server that configured credentials usually wants the tag mandatory; the flag
    // exists for the rollout window where some callers do not send one yet.
    bool required = true;
};

// Attribute keys the chain agrees on. The auth link writes the identity, the
// authorisation link writes the scope the call needed, and the audit link reads both --
// which is why the keys live next to the links rather than in either of them.
inline constexpr char kCallerIdentityAttribute[] = "caller.identity";
inline constexpr char kCallerScopeAttribute[] = "caller.scope";

namespace detail {

// The value of `key` in the call's attributes, or an empty string.
inline std::string attribute_of(const CallContext& context, const char* key) {
    const auto it = context.attributes.find(key);
    return it == context.attributes.end() ? std::string() : it->second;
}

}  // namespace detail

// The identity the auth link resolved, or an empty string when the chain has no auth
// link, or it was not required and the caller sent nothing.
inline std::string caller_identity_of(const CallContext& context) {
    return detail::attribute_of(context, kCallerIdentityAttribute);
}

// The permission the call needed, or an empty string when no authorisation link ran or
// the method required nothing.
inline std::string caller_scope_of(const CallContext& context) {
    return detail::attribute_of(context, kCallerScopeAttribute);
}

// Verifies the AUTH_TOKEN tag and records the identity in `attributes` under
// kCallerIdentityAttribute. The token is left in the metadata: the caller owns the copy
// a handler sees, and whether a secret belongs there is its decision, not a link's.
inline Interceptor make_auth_interceptor(AuthOptions options) {
    // Shared and const inside the closure: the chain outlives the options struct it was
    // built from, and comparing against a copy keeps a reload from tearing the list.
    auto credentials =
        std::make_shared<const std::vector<Credential>>(std::move(options.credentials));
    const bool required = options.required;
    return [credentials, required](CallContext& context, const Next& next) -> Expected<Buffer> {
        const std::optional<std::string>& token = context.metadata.auth_token;
        if (!token.has_value()) {
            if (!required) {
                return next();
            }
            return ErrorCode::UNAUTHENTICATED;
        }
        for (const Credential& credential : *credentials) {
            // Every credential is compared in constant time: memcmp() stops at the first
            // differing byte, which hands an attacker the length of the matching prefix one
            // measurement at a time.
            if (tinyrpc::constant_time_equal(credential.token, *token)) {
                context.attributes[kCallerIdentityAttribute] = credential.identity;
                return next();
            }
        }
        return ErrorCode::UNAUTHENTICATED;
    };
}

// One finished call, as the audit link sees it. `outcome` is what the call answered
// with, not what the handler returned: a link deeper in the chain may have refused it.
//
// The record type itself lives in the audit layer, because the admin plane writes the
// same records for configuration changes and must not have to include the RPC layer to
// do it. These aliases keep the names this header has always exposed.
using AuditRecord = audit::Record;
using AuditSink = audit::Sink;

// Reports every call to `sink` after the rest of the chain has answered, so the record
// carries the real outcome. A recording sink is a logging facility, not a policy: this
// link never changes an answer.
inline Interceptor make_audit_interceptor(AuditSink sink) {
    return [sink = std::move(sink)](CallContext& context, const Next& next) -> Expected<Buffer> {
        AuditRecord record;
        record.service = std::string(context.service);
        record.method = std::string(context.method);
        record.connection_id = context.connection_id;
        record.request_id = context.request_id;
        Expected<Buffer> outcome = next();
        // Read after the rest of the chain has run, so an audit link placed outermost
        // still names the caller an auth link further in resolved.
        record.caller = caller_identity_of(context);
        record.scope = caller_scope_of(context);
        if (sink) {
            context.on_complete(
                [sink, record = std::move(record)](const Expected<Buffer>& result) mutable {
                    record.outcome = result ? ErrorCode::OK : result.error();
                    sink(record);
                });
        }
        return outcome;
    };
}

// The key the per method quota, its overrides and its metric share: "Package.Service/Method".
// Slash between the two halves because that is how gRPC spells a full method name, and because
// a dot is legal inside both a service name and a method name -- joining on a dot would leave a
// key an operator cannot split back apart.
inline std::string method_quota_key(std::string_view service, std::string_view method) {
    std::string key;
    key.reserve(service.size() + 1 + method.size());
    key.append(service);
    key.push_back('/');
    key.append(method);
    return key;
}

// What the per method quota admits, and how much each method may hold.
struct ConcurrencyLimitOptions {
    // What a method the table does not name may hold. Every method the server can route falls
    // back to this, so a deployment gets a bound without listing its whole service table.
    std::size_t default_limit = METHOD_QUOTA_DEFAULT_LIMIT;
    // Per method overrides, keyed by the strings `method_quota_key` builds. Zero closes the
    // method: every call to it is refused, which is how one path is taken out of service
    // without a restart. A key nothing calls costs one map entry and nothing else.
    std::map<std::string, std::size_t> limits;
    // What a refused caller is told to wait, in milliseconds: the debug line the refusal writes
    // and the reply's metadata carry it, so a client that repeats can wait for the slot to free
    // instead of guessing. Advisory, and configurable because only the operator knows how long a
    // call to a given method takes to free its slot.
    std::uint32_t retry_hint_ms = METHOD_QUOTA_RETRY_HINT_MS;
};

// In-flight calls per key. A key is whatever the operator considers one pool of capacity; the
// link below uses "Package.Service/Method", and the table above can give each one its own bound.
class ConcurrencyLimiter {
public:
    // One number for every key, which is what a caller that never needed a table means.
    explicit ConcurrencyLimiter(std::size_t limit_per_key) noexcept
        : options_(ConcurrencyLimitOptions{limit_per_key, {}, METHOD_QUOTA_RETRY_HINT_MS}) {}

    explicit ConcurrencyLimiter(ConcurrencyLimitOptions options) : options_(std::move(options)) {}

    // True when the call may proceed, in which case the caller releases exactly once.
    bool acquire(std::string_view key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::string owned(key);
        const std::size_t limit = limit_for_locked(owned);
        const auto it = in_flight_.find(owned);
        if (it == in_flight_.end()) {
            if (limit == 0) {
                // A closed method is refused before it ever holds a slot, and counted like any
                // other refusal: an operator who closed it wants to see the calls it turned away.
                ++rejected_[owned];
                return false;
            }
            in_flight_.emplace(owned, 1);
            return true;
        }
        if (it->second >= limit) {
            ++rejected_[owned];
            return false;
        }
        ++it->second;
        return true;
    }

    void release(std::string_view key) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = in_flight_.find(std::string(key));
        if (it == in_flight_.end()) {
            return;
        }
        if (it->second > 1) {
            --it->second;
            return;
        }
        // Erased at zero, so a server that sees a long tail of one-off keys does not
        // keep an entry per key it has ever served.
        in_flight_.erase(it);
    }

    std::size_t in_flight(std::string_view key) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = in_flight_.find(std::string(key));
        return it == in_flight_.end() ? 0 : it->second;
    }

    // The bound this key is held to: its own entry, or the default.
    std::size_t limit_for(std::string_view key) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return limit_for_locked(std::string(key));
    }

    // Live knobs, for an operator who has decided a method is too expensive to admit at the
    // rate it was. Lowering a bound does not cut off what is already running: those calls
    // finish, and new ones wait for room under the new number. Like the identity bucket, a
    // change lands between calls rather than inside one.
    void set_limit(std::string_view key, std::size_t limit) {
        std::lock_guard<std::mutex> lock(mutex_);
        options_.limits[std::string(key)] = limit;
    }

    void set_default_limit(std::size_t limit) {
        std::lock_guard<std::mutex> lock(mutex_);
        options_.default_limit = limit;
    }

    // A copy, so a reader does not hold the mutex while it walks the table.
    ConcurrencyLimitOptions options() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return options_;
    }

    std::uint32_t retry_hint_ms() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return options_.retry_hint_ms;
    }

    // Publishes the refusals each method has taken, so a shed is attributable instead of only
    // visible as a lower request rate. Same shape as the peer and identity sheds: the counts
    // here are absolute and a registry takes deltas, so the last published value per method is
    // kept and two scrapes in a row report the same total rather than doubling it.
    //
    // One label, `method`, carrying the key the operator configured. Splitting it back into a
    // service and a method would be guessing where the service name ends for a service whose
    // own name contains the separator, and the quota's unit is the key: the same string a
    // ConcurrencyLimitOptions table is written in.
    //
    // The table is not trimmed here. It only gains a key that was refused, so its size is
    // bounded by the methods the server routes, and a registry that is full refuses the series
    // instead of growing.
    void publish_metrics(metrics::Registry& registry) {
        std::map<std::string, std::uint64_t> pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& entry : rejected_) {
                const auto published = published_rejected_.find(entry.first);
                const std::uint64_t seen =
                    published == published_rejected_.end() ? 0 : published->second;
                if (entry.second <= seen) {
                    continue;
                }
                pending.emplace(entry.first, entry.second - seen);
                published_rejected_[entry.first] = entry.second;
            }
        }
        for (const auto& entry : pending) {
            (void)registry.add_counter("tinyrpc_rpc_method_quota_shed_total",
                                       "Calls refused by the per method quota",
                                       {{"method", entry.first}}, entry.second);
        }
    }

private:
    std::size_t limit_for_locked(const std::string& key) const {
        const auto it = options_.limits.find(key);
        return it == options_.limits.end() ? options_.default_limit : it->second;
    }

    mutable std::mutex mutex_;
    ConcurrencyLimitOptions options_;
    std::unordered_map<std::string, std::size_t> in_flight_;
    // Refusals per key, and what has already reached the registry, so a scrape reports the
    // difference. Both are guarded by the same mutex as the live count: a refusal and a scrape
    // that disagreed about which happened first would report a total nobody could reproduce.
    std::map<std::string, std::uint64_t> rejected_;
    std::map<std::string, std::uint64_t> published_rejected_;
};

// The slot the server's own per method quota fills. Named so the server can tell a caller who
// wired this link by hand from a caller who asked for the built-in one: two quotas over one
// stream each see half the calls and shed at twice the intended rate.
inline constexpr char METHOD_QUOTA_LINK_NAME[] = "governance.method_quota";

// Refuses a call with RESOURCE_EXHAUSTED when its method already has its bound in flight.
// Keyed by method rather than by socket, which is what makes it per method capacity instead of
// per connection fairness -- and what stops a handler blocked inside one method from taking the
// capacity another method's callers need.
//
// RESOURCE_EXHAUSTED rather than OVERLOADED because that is what the peer and identity sheds
// answer and what the caller can act on, and because it is what the wire carries: a peer tells
// "a budget is spent" from "this process is busy" by the status alone.
inline InterceptorLink make_limit_interceptor(std::shared_ptr<ConcurrencyLimiter> limiter) {
    Interceptor link = [limiter = std::move(limiter)](CallContext& context,
                                                      const Next& next) -> Expected<Buffer> {
        const std::string key = method_quota_key(context.service, context.method);
        if (!limiter->acquire(key)) {
            // One line per refusal at debug: the caller asked for this level, and the
            // deployment reads the count rather than the lines. The generic failure line the
            // dispatch writes stays what it was -- a windowed one, since a shed repeats with
            // the traffic.
            const std::uint32_t hint = limiter->retry_hint_ms();
            TINYRPC_LOG_DEBUG(
                "method quota spent for %s (limit=%zu, in flight=%zu, retry after %u ms)",
                key.c_str(), limiter->limit_for(key), limiter->in_flight(key),
                static_cast<unsigned>(hint));
            // On the reply as well as in the line: a caller that reads the wait from the answer
            // repeats when the capacity is back, instead of at its own fixed pace.
            context.retry_hint_ms = hint;
            return ErrorCode::RESOURCE_EXHAUSTED;
        }
        // In a sync chain the slot returns however the next link exits, so a refusal
        // further down cannot leak capacity and ratchet the limiter shut. In a deferred
        // chain the slot is held until the call's completion hook runs, because an
        // async or streaming handler is still working after admission returns.
        bool release_by_hook = false;
        struct Release {
            ConcurrencyLimiter& limiter;
            const std::string& key;
            const bool& release_by_hook;
            ~Release() {
                if (!release_by_hook) {
                    limiter.release(key);
                }
            }
        } release{*limiter, key, release_by_hook};
        if (context.deferred_completion()) {
            context.on_complete([limiter, key](const Expected<Buffer>&) { limiter->release(key); });
            release_by_hook = true;
        }
        return next();
    };
    // Admission only: this link refuses or passes the call on, and never touches the reply, so
    // an in-place handler keeps encoding into the connection's scratch buffer.
    return InterceptorLink{METHOD_QUOTA_LINK_NAME, std::move(link), false};
}

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_INTERCEPTOR_HPP
