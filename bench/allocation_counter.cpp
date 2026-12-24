#include "allocation_counter.hpp"

#include <atomic>
#include <cstdlib>
#include <new>

namespace bench_count {
namespace {

std::atomic<std::size_t> g_allocations{0};

// Every allocation goes through malloc, and every delete through free. The count and the memory
// stay in one place: a replacement that counted but left the default allocator in charge would
// need the default to be reachable, and the replacements below would then have to know which
// ones they own.
void* counted(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

void* counted_aligned(std::size_t size, std::size_t alignment) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    // std::aligned_alloc wants a size that is a multiple of the alignment, and a zero size is
    // a valid request here like it is for the default operator new.
    const std::size_t wanted = size == 0 ? 1 : size;
    const std::size_t rounded = (wanted + alignment - 1) / alignment * alignment;
    void* memory = std::aligned_alloc(alignment, rounded);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

}  // namespace

std::size_t allocations() noexcept {
    return g_allocations.load(std::memory_order_relaxed);
}

void note(std::size_t count) noexcept {
    g_allocations.fetch_add(count, std::memory_order_relaxed);
}

}  // namespace bench_count

// The replacements themselves. A replacement function may not be inline, so they live in this
// translation unit rather than the header, and every form is replaced: a sized or aligned delete
// that fell through to the library's default would hand free() a pointer malloc() owns only by
// accident, and an aligned new that was not replaced would allocate without being counted.
void* operator new(std::size_t size) {
    return bench_count::counted(size);
}

void* operator new[](std::size_t size) {
    return bench_count::counted(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return bench_count::counted(size);
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return bench_count::counted(size);
    } catch (...) {
        return nullptr;
    }
}

void* operator new(std::size_t size, std::align_val_t alignment) {
    return bench_count::counted_aligned(size, static_cast<std::size_t>(alignment));
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return bench_count::counted_aligned(size, static_cast<std::size_t>(alignment));
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return bench_count::counted_aligned(size, static_cast<std::size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return bench_count::counted_aligned(size, static_cast<std::size_t>(alignment));
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete[](void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, std::align_val_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
    std::free(memory);
}
