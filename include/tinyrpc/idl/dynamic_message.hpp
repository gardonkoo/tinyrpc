#ifndef TINYRPC_IDL_DYNAMIC_MESSAGE_HPP
#define TINYRPC_IDL_DYNAMIC_MESSAGE_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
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

    bool as_bool() const noexcept { return bool_value_; }
    std::int64_t as_int64() const noexcept { return int64_value_; }
    std::uint64_t as_uint64() const noexcept { return uint64_value_; }
    double as_double() const noexcept { return double_value_; }
    // The owning form. A borrowed value reports an empty string here; read it through
    // as_string_view() when the field may be borrowed.
    const std::string& as_string() const noexcept { return bytes_value_; }
    // The value, owning or borrowed, as it should be written out.
    std::string_view as_string_view() const noexcept {
        return borrowed_ ? borrowed_value_ : std::string_view(bytes_value_);
    }
    // True while the value names bytes this object does not own.
    bool is_borrowed() const noexcept { return borrowed_; }
    // Materialises a borrowed value into the owning form, so it can be written in place.
    std::string& mutable_string() noexcept;

    std::size_t element_count() const noexcept { return elements_.size(); }
    const FieldValue& element(std::size_t index) const noexcept { return elements_[index]; }
    FieldValue& element(std::size_t index) noexcept { return elements_[index]; }
    FieldValue& add_element();
    void add_element(FieldValue element);

    DynamicMessage& mutable_message(const MessageDescriptor* descriptor);
    void set_message(std::unique_ptr<DynamicMessage> message);
    DynamicMessage* message() noexcept { return message_.get(); }
    const DynamicMessage* message() const noexcept { return message_.get(); }

private:
    bool present_ = false;
    bool bool_value_ = false;
    std::int64_t int64_value_ = 0;
    std::uint64_t uint64_value_ = 0;
    double double_value_ = 0.0;
    std::string bytes_value_;
    std::string_view borrowed_value_;
    bool borrowed_ = false;
    std::vector<FieldValue> elements_;
    std::unique_ptr<DynamicMessage> message_;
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

inline FieldValue::~FieldValue() = default;

inline FieldValue::FieldValue(const FieldValue& other)
    : present_(other.present_),
      bool_value_(other.bool_value_),
      int64_value_(other.int64_value_),
      uint64_value_(other.uint64_value_),
      double_value_(other.double_value_),
      bytes_value_(other.bytes_value_),
      borrowed_value_(other.borrowed_value_),
      borrowed_(other.borrowed_),
      elements_(other.elements_) {
    if (other.message_ != nullptr) {
        message_ = std::make_unique<DynamicMessage>(*other.message_);
    }
}

inline FieldValue& FieldValue::operator=(const FieldValue& other) {
    if (this == &other) {
        return *this;
    }
    present_ = other.present_;
    bool_value_ = other.bool_value_;
    int64_value_ = other.int64_value_;
    uint64_value_ = other.uint64_value_;
    double_value_ = other.double_value_;
    bytes_value_ = other.bytes_value_;
    borrowed_value_ = other.borrowed_value_;
    borrowed_ = other.borrowed_;
    elements_ = other.elements_;
    message_ =
        other.message_ != nullptr ? std::make_unique<DynamicMessage>(*other.message_) : nullptr;
    return *this;
}

inline FieldValue::FieldValue(FieldValue&& other) noexcept = default;

inline FieldValue& FieldValue::operator=(FieldValue&& other) noexcept = default;

inline void FieldValue::clear() noexcept {
    present_ = false;
    bool_value_ = false;
    int64_value_ = 0;
    uint64_value_ = 0;
    double_value_ = 0.0;
    bytes_value_.clear();
    borrowed_value_ = std::string_view();
    borrowed_ = false;
    elements_.clear();
    message_.reset();
}

inline void FieldValue::set_bool(bool value) noexcept {
    present_ = true;
    bool_value_ = value;
}

inline void FieldValue::set_int64(std::int64_t value) noexcept {
    present_ = true;
    int64_value_ = value;
}

inline void FieldValue::set_uint64(std::uint64_t value) noexcept {
    present_ = true;
    uint64_value_ = value;
}

inline void FieldValue::set_double(double value) noexcept {
    present_ = true;
    double_value_ = value;
}

inline void FieldValue::set_string(std::string value) {
    present_ = true;
    borrowed_value_ = std::string_view();
    borrowed_ = false;
    bytes_value_ = std::move(value);
}

inline void FieldValue::set_bytes(std::string value) {
    present_ = true;
    borrowed_value_ = std::string_view();
    borrowed_ = false;
    bytes_value_ = std::move(value);
}

inline void FieldValue::set_borrowed_string(std::string_view value) noexcept {
    present_ = true;
    bytes_value_.clear();
    borrowed_value_ = value;
    borrowed_ = true;
}

inline std::string& FieldValue::mutable_string() noexcept {
    if (borrowed_) {
        bytes_value_.assign(borrowed_value_.data(), borrowed_value_.size());
        borrowed_value_ = std::string_view();
        borrowed_ = false;
    }
    return bytes_value_;
}

inline FieldValue& FieldValue::add_element() {
    present_ = true;
    elements_.emplace_back();
    return elements_.back();
}

inline void FieldValue::add_element(FieldValue element) {
    present_ = true;
    elements_.push_back(std::move(element));
}

inline DynamicMessage& FieldValue::mutable_message(const MessageDescriptor* descriptor) {
    if (message_ == nullptr || message_->descriptor() != descriptor) {
        message_ = std::make_unique<DynamicMessage>(descriptor);
    }
    present_ = true;
    return *message_;
}

inline void FieldValue::set_message(std::unique_ptr<DynamicMessage> message) {
    present_ = message != nullptr;
    message_ = std::move(message);
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_DYNAMIC_MESSAGE_HPP
