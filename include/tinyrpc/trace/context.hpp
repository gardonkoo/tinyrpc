#ifndef TINYRPC_TRACE_CONTEXT_HPP
#define TINYRPC_TRACE_CONTEXT_HPP

#include "tinyrpc/trace/w3c.hpp"

namespace tinyrpc::trace {

namespace detail {

// Per thread, because a call is served on one thread and the frames it writes are written
// there too. A hop that starts on another thread is a hop whose owner has to scope the
// context again -- which is the same rule every other tracing implementation states, and
// the only one that needs no lock on the request path.
inline thread_local const TraceParent* scoped_parent = nullptr;

}  // namespace detail

// The call this thread is inside, or nullptr when it is inside none. A client that finds one
// puts it on the next hop without being told which call it is serving.
inline const TraceParent* current_parent() noexcept {
    return detail::scoped_parent;
}

// The span that made the call this thread is inside, when that context belongs to the
// trace named here. Zero otherwise, which is what a root span's parent is.
inline std::uint64_t parent_span_for(const codec::TraceId& trace_id) noexcept {
    const TraceParent* parent = detail::scoped_parent;
    if (parent == nullptr || parent->trace_id != trace_id) {
        return 0;
    }
    return parent->span_id;
}

// Makes `parent` the ambient context for as long as the scope lives, restoring whatever was
// there before it. Borrowed, not copied: the parent has to outlive the scope, which is why
// the usual statement is `ScopedTraceParent scope{context};` at the top of the handler that
// received `context`.
//
// Nesting is the point rather than an accident: a handler that calls another service scopes
// the context it was given, and a client inside it sees exactly that one.
class ScopedTraceParent {
public:
    explicit ScopedTraceParent(const TraceParent& parent) noexcept
        : previous_(detail::scoped_parent) {
        detail::scoped_parent = &parent;
    }

    ~ScopedTraceParent() { detail::scoped_parent = previous_; }

    ScopedTraceParent(const ScopedTraceParent&) = delete;
    ScopedTraceParent& operator=(const ScopedTraceParent&) = delete;

private:
    const TraceParent* previous_ = nullptr;
};

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_CONTEXT_HPP
