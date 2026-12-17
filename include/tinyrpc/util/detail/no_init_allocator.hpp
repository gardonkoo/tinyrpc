#ifndef TINYRPC_UTIL_NO_INIT_ALLOCATOR_HPP
#define TINYRPC_UTIL_NO_INIT_ALLOCATOR_HPP

#include <cstddef>
#include <new>
#include <utility>

namespace tinyrpc::util::detail {

// Allocator that default initializes instead of value initializing.
//
// std::vector<T> grows by default inserting new elements, which per the standard
// goes through allocator_traits::construct and therefore value initializes (i.e.
// zero fills) for built in types. Byte buffers are always written before they
// are read, so the zero fill is pure overhead; this allocator makes the intent
// explicit instead of relying on the implementation skipping it for trivial
// types.
template <typename T>
class NoInitAllocator {
public:
    using value_type = T;

    NoInitAllocator() = default;

    template <typename U>
    constexpr NoInitAllocator(const NoInitAllocator<U>&) noexcept {}

    T* allocate(std::size_t count) {
        if (count > max_size()) {
            throw std::bad_alloc();
        }
        return static_cast<T*>(::operator new(count * sizeof(T)));
    }

    void deallocate(T* pointer, std::size_t) noexcept { ::operator delete(pointer); }

    template <typename U>
    void construct(U* pointer) noexcept {
        ::new (static_cast<void*>(pointer)) U;
    }

    template <typename U, typename... Args>
    void construct(U* pointer, Args&&... args) {
        ::new (static_cast<void*>(pointer)) U(std::forward<Args>(args)...);
    }

    static constexpr std::size_t max_size() noexcept {
        return static_cast<std::size_t>(-1) / sizeof(T);
    }
};

template <typename T, typename U>
constexpr bool operator==(const NoInitAllocator<T>&, const NoInitAllocator<U>&) noexcept {
    return true;
}

template <typename T, typename U>
constexpr bool operator!=(const NoInitAllocator<T>&, const NoInitAllocator<U>&) noexcept {
    return false;
}

}  // namespace tinyrpc::util::detail

#endif  // TINYRPC_UTIL_NO_INIT_ALLOCATOR_HPP
