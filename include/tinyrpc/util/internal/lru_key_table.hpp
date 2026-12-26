#ifndef TINYRPC_UTIL_INTERNAL_LRU_KEY_TABLE_HPP
#define TINYRPC_UTIL_INTERNAL_LRU_KEY_TABLE_HPP

#include <cstddef>
#include <iterator>
#include <list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace tinyrpc::util::internal {

// A key -> value table that also remembers the order its keys were last used, so dropping the
// coldest one is a pop from the end of a list instead of a walk of the whole table.
//
// Why it exists: the tables the governance layer keys by something the peer chose (a source
// address, an identity resolved from a supplied credential) must stay bounded, and they used
// to pick their victim by scanning every entry while holding the one lock every request needs.
// A peer that rotates keys to keep such a table full turns that scan into the cost of a small
// bandwidth attack rather than a rare event.
//
// Two lists, not one. `coldest()` answers "the least recently used entry that may be dropped",
// and `pin()` is how an entry says it may not be: the edge policy keeps a peer that still holds
// an open socket out of reach of eviction, because forgetting its open count would let a caller
// over its quota buy itself back by making the table wrap around. Flagging those entries in a
// single list would put them back in the path of the scan, so a pinned entry moves to the other
// list and `coldest()` never looks at it.
//
// The key is stored in the node and the index holds a view into it. A node never moves after
// insertion, so the view stays valid until the node is erased -- and the erase path drops the
// index entry first, while the node it borrows from is still alive. That is what keeps the
// index from holding a second copy of every key.
//
// Not thread safe, like the tables it replaces: every caller already serializes its table under
// its own lock, and a second one here would only hide which lock protects what.
template <typename Value>
class LruKeyTable {
public:
    struct Entry {
        // Built in place from the arguments `insert` was handed. A bucket is not movable in
        // every table this serves -- a rate limiter's state is not something to copy around --
        // so the node is constructed where it will live rather than moved into place.
        template <typename... Args>
        Entry(std::string key_in, Args&&... args)
            : key(std::move(key_in)), value(std::forward<Args>(args)...) {}

        std::string key;
        Value value;
        // Which of the two lists holds this node. Kept in the node rather than beside the index
        // entry so a handle taken before a pin cannot later move the wrong list.
        bool pinned = false;
    };

    // What a caller keeps between calls. Not a bare list iterator: an entry lives in one of two
    // lists, and an iterator that may be compared against the other list's end() is a
    // comparison that cannot be written. `find` and `coldest` say "nothing here" with an empty
    // optional instead, so a position is only ever compared with another position.
    class Handle {
    public:
        Entry& operator*() const noexcept { return *position_; }
        Entry* operator->() const noexcept { return &*position_; }

        bool operator==(const Handle& other) const noexcept {
            return std::addressof(**this) == std::addressof(*other);
        }
        bool operator!=(const Handle& other) const noexcept { return !(*this == other); }

    private:
        friend class LruKeyTable;

        using Position = typename std::list<Entry>::iterator;

        explicit Handle(Position position) noexcept : position_(position) {}

        Position position_;
    };

    std::optional<Handle> find(std::string_view key) const {
        const auto found = index_.find(key);
        if (found == index_.end()) {
            return std::nullopt;
        }
        return found->second;
    }

    // Inserts at the recent end. An existing key is left where it is and handed back, so a
    // caller cannot replace a bucket that is holding tokens or a count it still needs.
    template <typename... Args>
    Handle insert(std::string_view key, Args&&... args) {
        if (const std::optional<Handle> existing = find(key)) {
            return *existing;
        }
        recent_.emplace_front(std::string(key), std::forward<Args>(args)...);
        const Handle handle{recent_.begin()};
        // The view points into the node that now owns the key, not into the caller's string.
        index_.emplace(std::string_view(handle->key), handle);
        return handle;
    }

    // The key was used: it becomes the most recent of the list it is in.
    void touch(Handle handle) {
        std::list<Entry>& list = handle->pinned ? pinned_ : recent_;
        list.splice(list.begin(), list, handle.position_);
    }

    // Out of reach of coldest(), and back in it. An entry released back is the most recently
    // used one, because it was in use until this call.
    void pin(Handle handle) {
        if (handle->pinned) {
            return;
        }
        pinned_.splice(pinned_.begin(), recent_, handle.position_);
        handle->pinned = true;
    }

    void unpin(Handle handle) {
        if (!handle->pinned) {
            return;
        }
        recent_.splice(recent_.begin(), pinned_, handle.position_);
        handle->pinned = false;
    }

    // The least recently used entry that may be dropped, or nothing when every entry is pinned.
    std::optional<Handle> coldest() {
        if (recent_.empty()) {
            return std::nullopt;
        }
        return Handle{std::prev(recent_.end())};
    }

    void erase(Handle handle) {
        // The index entry goes first: its key is a view into the node that is about to die.
        index_.erase(std::string_view(handle->key));
        std::list<Entry>& list = handle->pinned ? pinned_ : recent_;
        list.erase(handle.position_);
    }

    std::size_t size() const noexcept { return recent_.size() + pinned_.size(); }

    bool empty() const noexcept { return recent_.empty() && pinned_.empty(); }

    // Every entry, whatever list it is in and in no particular order. For a live knob an admin
    // plane turns, which has to reach a bucket without knowing whether it is pinned.
    template <typename Fn>
    void for_each(Fn&& fn) {
        for (Entry& entry : recent_) {
            fn(entry);
        }
        for (Entry& entry : pinned_) {
            fn(entry);
        }
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (const Entry& entry : recent_) {
            fn(entry);
        }
        for (const Entry& entry : pinned_) {
            fn(entry);
        }
    }

private:
    // Recently used first: the front of each list is the last entry touched in it.
    std::list<Entry> recent_;
    std::list<Entry> pinned_;
    std::unordered_map<std::string_view, Handle> index_;
};

}  // namespace tinyrpc::util::internal

#endif  // TINYRPC_UTIL_INTERNAL_LRU_KEY_TABLE_HPP
