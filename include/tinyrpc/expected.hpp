#ifndef TINYRPC_EXPECTED_HPP
#define TINYRPC_EXPECTED_HPP

#include <cstdlib>
#include <new>
#include <type_traits>
#include <utility>

#include "tinyrpc/error_code.hpp"

namespace tinyrpc {

namespace detail {

template <typename T>
void* slot_address(T* slot) noexcept {
    return reinterpret_cast<void*>(slot);
}

}  // namespace detail

// A minimal Expected<T, E> used across the framework instead of exceptions.
//
// Contract:
//   * Constructing from a value type means success.
//   * Constructing from an error type means failure.
//   * Accessing value() on an error or error() on a value terminates the
//     process; call sites must check has_value() first.
template <typename T, typename E = ErrorCode>
class [[nodiscard]] Expected {
    static_assert(!std::is_reference_v<T>, "Expected cannot hold a reference type");
    static_assert(!std::is_same_v<std::remove_cv_t<T>, std::remove_cv_t<E>>,
                  "value type and error type must differ");
    static_assert(!std::is_void_v<T>, "use Expected<void, E> for empty results");

public:
    using value_type = T;
    using error_type = E;

    Expected(const T& value) : has_value_(true) {
        ::new (detail::slot_address(&storage_.value)) T(value);
    }

    Expected(T&& value) : has_value_(true) {
        ::new (detail::slot_address(&storage_.value)) T(std::move(value));
    }

    Expected(const E& error) : has_value_(false) {
        ::new (detail::slot_address(&storage_.error)) E(error);
    }

    Expected(E&& error) : has_value_(false) {
        ::new (detail::slot_address(&storage_.error)) E(std::move(error));
    }

    Expected(const Expected& other) : has_value_(other.has_value_) {
        if (has_value_) {
            ::new (detail::slot_address(&storage_.value)) T(other.storage_.value);
        } else {
            ::new (detail::slot_address(&storage_.error)) E(other.storage_.error);
        }
    }

    Expected(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                        std::is_nothrow_move_constructible_v<E>)
        : has_value_(other.has_value_) {
        if (has_value_) {
            ::new (detail::slot_address(&storage_.value)) T(std::move(other.storage_.value));
        } else {
            ::new (detail::slot_address(&storage_.error)) E(std::move(other.storage_.error));
        }
    }

    ~Expected() { destroy(); }

    Expected& operator=(const Expected& other) {
        if (this == &other) {
            return *this;
        }
        if (has_value_ == other.has_value_) {
            if (has_value_) {
                storage_.value = other.storage_.value;
            } else {
                storage_.error = other.storage_.error;
            }
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (has_value_) {
            ::new (detail::slot_address(&storage_.value)) T(other.storage_.value);
        } else {
            ::new (detail::slot_address(&storage_.error)) E(other.storage_.error);
        }
        return *this;
    }

    Expected& operator=(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                                   std::is_nothrow_move_assignable_v<T> &&
                                                   std::is_nothrow_move_constructible_v<E> &&
                                                   std::is_nothrow_move_assignable_v<E>) {
        if (this == &other) {
            return *this;
        }
        if (has_value_ == other.has_value_) {
            if (has_value_) {
                storage_.value = std::move(other.storage_.value);
            } else {
                storage_.error = std::move(other.storage_.error);
            }
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (has_value_) {
            ::new (detail::slot_address(&storage_.value)) T(std::move(other.storage_.value));
        } else {
            ::new (detail::slot_address(&storage_.error)) E(std::move(other.storage_.error));
        }
        return *this;
    }

    bool has_value() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    T& value() & noexcept {
        ensure_value();
        return storage_.value;
    }

    const T& value() const& noexcept {
        ensure_value();
        return storage_.value;
    }

    T&& value() && noexcept {
        ensure_value();
        return std::move(storage_.value);
    }

    E& error() & noexcept {
        ensure_error();
        return storage_.error;
    }

    const E& error() const& noexcept {
        ensure_error();
        return storage_.error;
    }

    T& operator*() & noexcept { return value(); }
    const T& operator*() const& noexcept { return value(); }
    T* operator->() noexcept { return &value(); }
    const T* operator->() const noexcept { return &value(); }

    template <typename U>
    T value_or(U&& default_value) const& {
        return has_value_ ? storage_.value : static_cast<T>(std::forward<U>(default_value));
    }

    template <typename U>
    T value_or(U&& default_value) && {
        return has_value_ ? std::move(storage_.value)
                          : static_cast<T>(std::forward<U>(default_value));
    }

private:
    union Storage {
        Storage() noexcept {}
        ~Storage() noexcept {}
        T value;
        E error;
    };

    void ensure_value() const noexcept {
        if (!has_value_) {
            std::abort();
        }
    }

    void ensure_error() const noexcept {
        if (has_value_) {
            std::abort();
        }
    }

    void destroy() noexcept {
        if (has_value_) {
            storage_.value.~T();
        } else {
            storage_.error.~E();
        }
    }

    Storage storage_;
    bool has_value_;
};

// Specialization for results that only carry success or failure.
template <typename E>
class [[nodiscard]] Expected<void, E> {
public:
    using value_type = void;
    using error_type = E;

    Expected() noexcept : has_value_(true) {}

    Expected(const E& error) : has_value_(false) {
        ::new (detail::slot_address(&storage_.error)) E(error);
    }

    Expected(E&& error) : has_value_(false) {
        ::new (detail::slot_address(&storage_.error)) E(std::move(error));
    }

    Expected(const Expected& other) : has_value_(other.has_value_) {
        if (!has_value_) {
            ::new (detail::slot_address(&storage_.error)) E(other.storage_.error);
        }
    }

    Expected(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<E>)
        : has_value_(other.has_value_) {
        if (!has_value_) {
            ::new (detail::slot_address(&storage_.error)) E(std::move(other.storage_.error));
        }
    }

    ~Expected() { destroy(); }

    Expected& operator=(const Expected& other) {
        if (this == &other) {
            return *this;
        }
        if (!has_value_ && !other.has_value_) {
            storage_.error = other.storage_.error;
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (!has_value_) {
            ::new (detail::slot_address(&storage_.error)) E(other.storage_.error);
        }
        return *this;
    }

    Expected& operator=(Expected&& other) noexcept(std::is_nothrow_move_constructible_v<E> &&
                                                   std::is_nothrow_move_assignable_v<E>) {
        if (this == &other) {
            return *this;
        }
        if (!has_value_ && !other.has_value_) {
            storage_.error = std::move(other.storage_.error);
            return *this;
        }
        destroy();
        has_value_ = other.has_value_;
        if (!has_value_) {
            ::new (detail::slot_address(&storage_.error)) E(std::move(other.storage_.error));
        }
        return *this;
    }

    bool has_value() const noexcept { return has_value_; }
    explicit operator bool() const noexcept { return has_value_; }

    E& error() & noexcept {
        ensure_error();
        return storage_.error;
    }

    const E& error() const& noexcept {
        ensure_error();
        return storage_.error;
    }

private:
    union Storage {
        Storage() noexcept {}
        ~Storage() noexcept {}
        E error;
    };

    void ensure_error() const noexcept {
        if (has_value_) {
            std::abort();
        }
    }

    void destroy() noexcept {
        if (!has_value_) {
            storage_.error.~E();
        }
    }

    Storage storage_;
    bool has_value_;
};

template <typename T = void>
inline Expected<T, ErrorCode> make_error(ErrorCode code) {
    return Expected<T, ErrorCode>(code);
}

inline Expected<void, ErrorCode> make_ok() {
    return Expected<void, ErrorCode>();
}

}  // namespace tinyrpc

#endif  // TINYRPC_EXPECTED_HPP
