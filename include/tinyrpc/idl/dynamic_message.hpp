#ifndef TINYRPC_IDL_DYNAMIC_MESSAGE_HPP
#define TINYRPC_IDL_DYNAMIC_MESSAGE_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/idl/descriptor.hpp"

namespace tinyrpc::idl {

class DynamicMessage;

// Storage for one field occurrence.
//
// A FieldValue holds exactly one representation at a time; the field descriptor
// decides which accessor is meaningful. Message fields recurse through
// DynamicMessage, repeated fields recurse through the element vector.
class FieldValue {
public:
    FieldValue() = default;
    ~FieldValue();

    FieldValue(const FieldValue& other);
    FieldValue& operator=(const FieldValue& other);
    FieldValue(FieldValue&& other) noexcept;
    FieldValue& operator=(FieldValue&& other) noexcept;

    bool has_value() const noexcept { return present_; }

    void clear() noexcept;

    void set_bool(bool value) noexcept;
    void set_int64(std::int64_t value) noexcept;
    void set_uint64(std::uint64_t value) noexcept;
    void set_double(double value) noexcept;
    void set_string(std::string value);
    void set_bytes(std::string value);

    // Stores the field as a view into bytes somebody else owns, which is what a `borrowed`
    // field decodes into. Nothing here copies them and nothing here keeps them alive.
    void set_borrowed_string(std::string_view value) noexcept;

    bool as_bool() const noexcept { return kind_ == Kind::scalar && storage_.uint64_value != 0; }
    std::int64_t as_int64() const noexcept {
        return kind_ == Kind::scalar ? storage_.int64_value : 0;
    }
    std::uint64_t as_uint64() const noexcept {
        return kind_ == Kind::scalar ? storage_.uint64_value : 0;
    }
    double as_double() const noexcept {
        return kind_ == Kind::scalar ? storage_.double_value : 0.0;
    }
    // The owning form. A borrowed value reports an empty string here; read it through
    // as_string_view() when the field may be borrowed.
    const std::string& as_string() const noexcept {
        return kind_ == Kind::string ? storage_.bytes_value : empty_string();
    }
    // The value, owning or borrowed, as it should be written out.
    std::string_view as_string_view() const noexcept {
        switch (kind_) {
            case Kind::string:
                return storage_.bytes_value;
            case Kind::borrowed:
                return storage_.borrowed_value;
            case Kind::scalar:
            case Kind::elements:
            case Kind::message:
            case Kind::none:
                break;
        }
        return std::string_view();
    }
    // True while the value names bytes this object does not own.
    bool is_borrowed() const noexcept { return kind_ == Kind::borrowed; }
    // Materialises a borrowed value into the owning form, so it can be written in place.
    std::string& mutable_string() noexcept;

    std::size_t element_count() const noexcept {
        return kind_ == Kind::elements ? storage_.elements.size() : 0;
    }
    const FieldValue& element(std::size_t index) const noexcept {
        return kind_ == Kind::elements ? storage_.elements[index] : absent_value();
    }
    FieldValue& element(std::size_t index) noexcept { return storage_.elements[index]; }
    FieldValue& add_element();
    void add_element(FieldValue element);

    DynamicMessage& mutable_message(const MessageDescriptor* descriptor);
    void set_message(std::unique_ptr<DynamicMessage> message);
    DynamicMessage* message() noexcept {
        return kind_ == Kind::message ? storage_.message.get() : nullptr;
    }
    const DynamicMessage* message() const noexcept {
        return kind_ == Kind::message ? storage_.message.get() : nullptr;
    }

private:
    // One representation at a time, in one piece of storage. The three scalar widths share
    // eight bytes because the descriptor already says which one a field means, and everything
    // else a value can hold takes the same space as the largest of them. `kind_` says which
    // member is alive, so every transition ends the previous one first.
    enum class Kind : std::uint8_t { none, scalar, string, borrowed, elements, message };

    union Storage {
        std::uint64_t uint64_value;
        std::int64_t int64_value;
        double double_value;
        std::string bytes_value;
        std::string_view borrowed_value;
        std::vector<FieldValue> elements;
        std::unique_ptr<DynamicMessage> message;

        // No member is alive yet, so the bytes are cleared rather than one member
        // initialized: a member that is placed here later then starts from a state the
        // optimiser can follow, instead of from bytes only one width had written.
        Storage() noexcept { std::memset(static_cast<void*>(this), 0, sizeof(Storage)); }
        ~Storage() {}
    };

    static const std::string& empty_string() noexcept;
    static const FieldValue& absent_value() noexcept;

    // Ends the live representation without releasing its storage: what a cleared value means.
    void clear_representation() noexcept;
    // Ends the live representation and releases what it held.
    void destroy_representation() noexcept;
    // Ends the nested message a field owns. See the definition for why this is a call.
    static void release_message(std::unique_ptr<DynamicMessage>& slot) noexcept;
    // Builds this object from a destroyed state; the caller sets present_ beforehand.
    void copy_representation(const FieldValue& other);
    void move_representation(FieldValue& other) noexcept;

    Storage storage_;
    Kind kind_ = Kind::none;
    bool present_ = false;
};

// Descriptor driven message instance. Values are stored in descriptor field
// order, so a field number lookup is a linear scan of the descriptor only.
//
// The first MESSAGE_INLINE_FIELDS slots live inside the object: a request is built once per
// call and should not pay a heap allocation for its handful of fields. A message that
// declares more fields allocates one block for the slots past that point.
class DynamicMessage {
public:
    DynamicMessage() = default;

    explicit DynamicMessage(const MessageDescriptor* descriptor)
        : descriptor_(descriptor),
          field_count_(descriptor == nullptr ? std::size_t{0} : descriptor->field_count) {}

    const MessageDescriptor* descriptor() const noexcept { return descriptor_; }

    std::size_t field_count() const noexcept { return field_count_; }

    FieldValue& field_at(std::size_t index) noexcept { return slot(index); }
    const FieldValue& field_at(std::size_t index) const noexcept { return slot(index); }

    FieldValue* mutable_field(std::uint32_t number) noexcept {
        const FieldDescriptor* descriptor = lookup(number);
        if (descriptor == nullptr) {
            return nullptr;
        }
        return &slot(static_cast<std::size_t>(descriptor - descriptor_->fields));
    }

    const FieldValue* find_field(std::uint32_t number) const noexcept {
        const FieldDescriptor* descriptor = lookup(number);
        if (descriptor == nullptr) {
            return nullptr;
        }
        return &slot(static_cast<std::size_t>(descriptor - descriptor_->fields));
    }

    bool has_field(std::uint32_t number) const noexcept {
        const FieldValue* field = find_field(number);
        return field != nullptr && (field->has_value() || field->element_count() != 0);
    }

    void clear() noexcept {
        for (FieldValue& value : inline_fields_) {
            value.clear();
        }
        for (FieldValue& value : overflow_fields_) {
            value.clear();
        }
        unknown_fields_.clear();
    }

    // Raw bytes (tag and value) of every wire field this descriptor did not know.
    // They are preserved verbatim so decode -> encode round-trips newer peers' fields.
    void add_unknown_field(std::string raw) { unknown_fields_.push_back(std::move(raw)); }
    const std::vector<std::string>& unknown_fields() const noexcept { return unknown_fields_; }
    bool has_unknown_fields() const noexcept { return !unknown_fields_.empty(); }

private:
    const FieldDescriptor* lookup(std::uint32_t number) const noexcept {
        if (descriptor_ == nullptr) {
            return nullptr;
        }
        return descriptor_->find_field(number);
    }

    // The block past the inline slots is built on the first field that needs it, so a wide
    // message that only touches its first few fields costs nothing extra.
    FieldValue& slot(std::size_t index) {
        if (index < MESSAGE_INLINE_FIELDS) {
            return inline_fields_[index];
        }
        if (overflow_fields_.size() <= index - MESSAGE_INLINE_FIELDS) {
            overflow_fields_.resize(field_count_ - MESSAGE_INLINE_FIELDS);
        }
        return overflow_fields_[index - MESSAGE_INLINE_FIELDS];
    }

    const FieldValue& slot(std::size_t index) const noexcept {
        if (index < MESSAGE_INLINE_FIELDS) {
            return inline_fields_[index];
        }
        const std::size_t offset = index - MESSAGE_INLINE_FIELDS;
        return offset < overflow_fields_.size() ? overflow_fields_[offset] : absent_field();
    }

    // Stands in for a slot the message never built: it is empty, and nobody may write to it.
    static const FieldValue& absent_field() noexcept {
        static const FieldValue empty;
        return empty;
    }

    const MessageDescriptor* descriptor_ = nullptr;
    std::size_t field_count_ = 0;
    std::array<FieldValue, MESSAGE_INLINE_FIELDS> inline_fields_{};
    std::vector<FieldValue> overflow_fields_;
    std::vector<std::string> unknown_fields_;
};

// ---------------------------------------------------------------------------
// FieldValue implementation: defined after DynamicMessage so the nested message
// type is complete.
// ---------------------------------------------------------------------------

inline const std::string& FieldValue::empty_string() noexcept {
    static const std::string empty;
    return empty;
}

inline const FieldValue& FieldValue::absent_value() noexcept {
    static const FieldValue empty;
    return empty;
}

inline void FieldValue::clear_representation() noexcept {
    switch (kind_) {
        case Kind::string:
            storage_.bytes_value.clear();
            break;
        case Kind::elements:
            storage_.elements.clear();
            break;
        case Kind::message:
            storage_.message.reset();
            break;
        case Kind::borrowed:
            storage_.borrowed_value = std::string_view();
            break;
        case Kind::scalar:
            storage_.uint64_value = 0;
            break;
        case Kind::none:
            break;
    }
    present_ = false;
}

inline void FieldValue::destroy_representation() noexcept {
    switch (kind_) {
        case Kind::string:
            std::destroy_at(std::addressof(storage_.bytes_value));
            break;
        case Kind::elements:
            std::destroy_at(std::addressof(storage_.elements));
            break;
        case Kind::message:
            release_message(storage_.message);
            break;
        case Kind::scalar:
        case Kind::borrowed:
        case Kind::none:
            break;
    }
    kind_ = Kind::none;
    present_ = false;
}

// Deliberately a call rather than an inline destroy. The value storage holds a std::string in the
// same bytes, and a string keeps a pointer to its own small buffer there, so a delete folded into
// that store reads as freeing an interior pointer: gcc 11 reports -Wfree-nonheap-object for a block
// that did come from new, at -O3 and only on that branch. Keeping the teardown in its own frame
// settles the question for every compiler (gcc 10, gcc 11, gcc 13 and clang 18 all build the same
// code clean); moving the pointer out of the storage instead would push FieldValue past the one
// representation's worth of bytes it is held to.
#if defined(__GNUC__)
[[gnu::noinline]]
#endif
inline void FieldValue::release_message(std::unique_ptr<DynamicMessage>& slot) noexcept {
    slot.reset();
}

inline void FieldValue::copy_representation(const FieldValue& other) {
    switch (other.kind_) {
        case Kind::scalar:
            storage_.uint64_value = other.storage_.uint64_value;
            kind_ = Kind::scalar;
            break;
        case Kind::borrowed:
            ::new (static_cast<void*>(std::addressof(storage_.borrowed_value)))
                std::string_view(other.storage_.borrowed_value);
            kind_ = Kind::borrowed;
            break;
        case Kind::string:
            ::new (static_cast<void*>(std::addressof(storage_.bytes_value)))
                std::string(other.storage_.bytes_value);
            kind_ = Kind::string;
            break;
        case Kind::elements:
            ::new (static_cast<void*>(std::addressof(storage_.elements)))
                std::vector<FieldValue>(other.storage_.elements);
            kind_ = Kind::elements;
            break;
        case Kind::message:
            ::new (static_cast<void*>(std::addressof(storage_.message)))
                std::unique_ptr<DynamicMessage>(
                    other.storage_.message != nullptr
                        ? std::make_unique<DynamicMessage>(*other.storage_.message)
                        : nullptr);
            kind_ = Kind::message;
            break;
        case Kind::none:
            break;
    }
}

inline void FieldValue::move_representation(FieldValue& other) noexcept {
    switch (other.kind_) {
        case Kind::scalar:
            storage_.uint64_value = other.storage_.uint64_value;
            kind_ = Kind::scalar;
            break;
        case Kind::borrowed:
            ::new (static_cast<void*>(std::addressof(storage_.borrowed_value)))
                std::string_view(other.storage_.borrowed_value);
            kind_ = Kind::borrowed;
            break;
        case Kind::string:
            ::new (static_cast<void*>(std::addressof(storage_.bytes_value)))
                std::string(std::move(other.storage_.bytes_value));
            kind_ = Kind::string;
            break;
        case Kind::elements:
            ::new (static_cast<void*>(std::addressof(storage_.elements)))
                std::vector<FieldValue>(std::move(other.storage_.elements));
            kind_ = Kind::elements;
            break;
        case Kind::message:
            ::new (static_cast<void*>(std::addressof(storage_.message)))
                std::unique_ptr<DynamicMessage>(std::move(other.storage_.message));
            kind_ = Kind::message;
            break;
        case Kind::none:
            break;
    }
}

inline FieldValue::~FieldValue() {
    destroy_representation();
}

inline FieldValue::FieldValue(const FieldValue& other) : present_(other.present_) {
    copy_representation(other);
}

inline FieldValue& FieldValue::operator=(const FieldValue& other) {
    if (this == &other) {
        return *this;
    }
    destroy_representation();
    present_ = other.present_;
    copy_representation(other);
    return *this;
}

inline FieldValue::FieldValue(FieldValue&& other) noexcept : present_(other.present_) {
    move_representation(other);
    other.destroy_representation();
}

inline FieldValue& FieldValue::operator=(FieldValue&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    destroy_representation();
    present_ = other.present_;
    move_representation(other);
    other.destroy_representation();
    return *this;
}

inline void FieldValue::clear() noexcept {
    clear_representation();
}

inline void FieldValue::set_bool(bool value) noexcept {
    if (kind_ != Kind::scalar) {
        destroy_representation();
        kind_ = Kind::scalar;
    }
    storage_.uint64_value = value ? 1U : 0U;
    present_ = true;
}

inline void FieldValue::set_int64(std::int64_t value) noexcept {
    if (kind_ != Kind::scalar) {
        destroy_representation();
        kind_ = Kind::scalar;
    }
    storage_.int64_value = value;
    present_ = true;
}

inline void FieldValue::set_uint64(std::uint64_t value) noexcept {
    if (kind_ != Kind::scalar) {
        destroy_representation();
        kind_ = Kind::scalar;
    }
    storage_.uint64_value = value;
    present_ = true;
}

inline void FieldValue::set_double(double value) noexcept {
    if (kind_ != Kind::scalar) {
        destroy_representation();
        kind_ = Kind::scalar;
    }
    storage_.double_value = value;
    present_ = true;
}

inline void FieldValue::set_string(std::string value) {
    if (kind_ == Kind::string) {
        storage_.bytes_value = std::move(value);
        present_ = true;
        return;
    }
    destroy_representation();
    ::new (static_cast<void*>(std::addressof(storage_.bytes_value))) std::string(std::move(value));
    kind_ = Kind::string;
    present_ = true;
}

inline void FieldValue::set_bytes(std::string value) {
    set_string(std::move(value));
}

inline void FieldValue::set_borrowed_string(std::string_view value) noexcept {
    destroy_representation();
    ::new (static_cast<void*>(std::addressof(storage_.borrowed_value))) std::string_view(value);
    kind_ = Kind::borrowed;
    present_ = true;
}

inline std::string& FieldValue::mutable_string() noexcept {
    if (kind_ == Kind::string) {
        return storage_.bytes_value;
    }
    std::string materialized;
    if (kind_ == Kind::borrowed) {
        materialized.assign(storage_.borrowed_value.data(), storage_.borrowed_value.size());
    }
    destroy_representation();
    ::new (static_cast<void*>(std::addressof(storage_.bytes_value)))
        std::string(std::move(materialized));
    kind_ = Kind::string;
    present_ = true;
    return storage_.bytes_value;
}

inline FieldValue& FieldValue::add_element() {
    if (kind_ != Kind::elements) {
        destroy_representation();
        ::new (static_cast<void*>(std::addressof(storage_.elements))) std::vector<FieldValue>();
        kind_ = Kind::elements;
    }
    present_ = true;
    storage_.elements.emplace_back();
    return storage_.elements.back();
}

inline void FieldValue::add_element(FieldValue element) {
    if (kind_ != Kind::elements) {
        destroy_representation();
        ::new (static_cast<void*>(std::addressof(storage_.elements))) std::vector<FieldValue>();
        kind_ = Kind::elements;
    }
    present_ = true;
    storage_.elements.push_back(std::move(element));
}

inline DynamicMessage& FieldValue::mutable_message(const MessageDescriptor* descriptor) {
    if (kind_ != Kind::message) {
        destroy_representation();
        ::new (static_cast<void*>(std::addressof(storage_.message)))
            std::unique_ptr<DynamicMessage>();
        kind_ = Kind::message;
    }
    if (storage_.message == nullptr || storage_.message->descriptor() != descriptor) {
        storage_.message = std::make_unique<DynamicMessage>(descriptor);
    }
    present_ = true;
    return *storage_.message;
}

inline void FieldValue::set_message(std::unique_ptr<DynamicMessage> message) {
    if (kind_ != Kind::message) {
        destroy_representation();
        ::new (static_cast<void*>(std::addressof(storage_.message)))
            std::unique_ptr<DynamicMessage>();
        kind_ = Kind::message;
    }
    present_ = message != nullptr;
    storage_.message = std::move(message);
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_DYNAMIC_MESSAGE_HPP
