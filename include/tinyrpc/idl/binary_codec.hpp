#ifndef TINYRPC_IDL_BINARY_CODEC_HPP
#define TINYRPC_IDL_BINARY_CODEC_HPP

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "tinyrpc/codec/internal/endian.hpp"
#include "tinyrpc/codec/internal/varint.hpp"
#include "tinyrpc/codec/internal/zigzag.hpp"
#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::idl {

// Descriptor driven binary message codec.
//
// Wire format (proto compatible):
//   tag            varint  (field_number << 3) | wire_type
//   VARINT         varint  bool / int32 / int64 / uint32 / uint64 / sint / enum
//   FIXED32        4 bytes little endian  fixed32 / sfixed32 / float
//   FIXED64        8 bytes little endian  fixed64 / sfixed64 / double
//   LEN            varint length + bytes  string / bytes / nested message /
//                                         packed repeated numeric
//
// Repeated numeric fields are written packed when the descriptor sets packed,
// and both packed and unpacked input are accepted on decode. Unknown fields are
// skipped, so newer peers can add fields without breaking older readers.
namespace detail {

inline void append_tag(std::uint32_t number, WireType wire, Buffer& output) {
    const std::uint64_t tag =
        (static_cast<std::uint64_t>(number) << 3U) | static_cast<std::uint64_t>(wire);
    ::tinyrpc::codec::internal::append_varint(tag, output);
}

inline void append_fixed32(std::uint32_t value, Buffer& output) {
    std::uint8_t bytes[4] = {};
    ::tinyrpc::codec::internal::store_u32_le(bytes, value);
    output.append(bytes, sizeof(bytes));
}

inline void append_fixed64(std::uint64_t value, Buffer& output) {
    std::uint8_t bytes[8] = {};
    ::tinyrpc::codec::internal::store_u64_le(bytes, value);
    output.append(bytes, sizeof(bytes));
}

inline std::uint32_t float_to_bits(float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

inline float bits_to_float(std::uint32_t bits) noexcept {
    float value = 0.0F;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline std::uint64_t double_to_bits(double value) noexcept {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

inline double bits_to_double(std::uint64_t bits) noexcept {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline std::int32_t truncate_to_int32(std::uint64_t raw) noexcept {
    const std::uint32_t low = static_cast<std::uint32_t>(raw & 0xFFFFFFFFULL);
    std::int32_t value = 0;
    std::memcpy(&value, &low, sizeof(value));
    return value;
}

inline std::int64_t bit_cast_int64(std::uint64_t raw) noexcept {
    std::int64_t value = 0;
    std::memcpy(&value, &raw, sizeof(value));
    return value;
}

// Where each key of one map field already sits, so a repeated key costs one hash lookup
// instead of a scan of every entry decoded so far. Without it a peer that sends
// MESSAGE_MAX_MAP_ENTRIES entries with distinct keys makes decoding quadratic: 65536
// entries against a linear upsert is 2^31 key comparisons for one 8 MiB frame.
//
// The bucket holds positions, and a hit is confirmed with map_key_equal, so the index can
// only ever narrow the search - the last-wins semantics still come from the same comparison
// the linear path uses, and a hash collision costs one extra comparison, not a wrong answer.
struct MapFieldIndex {
    std::unordered_map<std::size_t, std::vector<std::size_t>> by_key;
};

using MapIndexScratch = std::unordered_map<std::uint32_t, MapFieldIndex>;

Expected<void> encode_message_internal(const DynamicMessage& message, Buffer& output,
                                       std::size_t depth);
Expected<void> validate_required_internal(const DynamicMessage& message, std::size_t depth);
Expected<void> decode_message_internal(BufferView input, DynamicMessage& message,
                                       std::size_t depth);
Expected<void> decode_fields_internal(BufferView& remaining, DynamicMessage& message,
                                      std::size_t depth, std::uint32_t group_end_number,
                                      MapIndexScratch* map_index = nullptr);

// Compares two map key values according to the key scalar type.
inline bool map_key_equal(const FieldValue& left, const FieldValue& right,
                          FieldType key_type) noexcept {
    switch (key_type) {
        case FieldType::BOOL:
            return left.as_bool() == right.as_bool();
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::ENUM:
            return left.as_int64() == right.as_int64();
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
            return left.as_uint64() == right.as_uint64();
        case FieldType::STRING:
            return left.as_string_view() == right.as_string_view();
        default:
            return false;
    }
}

// Hash of a map key, using the same type split as map_key_equal. False means the key type
// is not one this index can digest, and the caller falls back to the linear scan.
inline bool map_key_digest(const FieldValue& value, FieldType key_type,
                           std::size_t& digest) noexcept {
    switch (key_type) {
        case FieldType::BOOL:
            digest = std::hash<std::uint64_t>{}(value.as_bool() ? 1U : 0U);
            return true;
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::ENUM:
            digest = std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(value.as_int64()));
            return true;
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
            digest = std::hash<std::uint64_t>{}(value.as_uint64());
            return true;
        case FieldType::STRING:
            digest = std::hash<std::string_view>{}(value.as_string_view());
            return true;
        default:
            return false;
    }
}

inline const FieldValue* entry_key(const DynamicMessage& entry) noexcept {
    if (entry.descriptor() == nullptr) {
        return nullptr;
    }
    return entry.find_field(1);
}

// Inserts a decoded map entry, overwriting the existing entry that shares the
// same key. Wire duplicates therefore resolve to last-wins, matching the
// protobuf map semantic.
inline Expected<void> upsert_map_entry(FieldValue& map_value, const FieldDescriptor& field,
                                       std::unique_ptr<DynamicMessage> entry,
                                       MapIndexScratch* map_index = nullptr) {
    const FieldValue* incoming_key = entry_key(*entry);
    if (incoming_key == nullptr) {
        return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
    }
    std::size_t digest = 0;
    MapFieldIndex* field_index = nullptr;
    if (map_index != nullptr && map_key_digest(*incoming_key, field.key_type, digest)) {
        field_index = &(*map_index)[field.number];
    }
    if (field_index != nullptr) {
        std::vector<std::size_t>& bucket = field_index->by_key[digest];
        for (const std::size_t candidate : bucket) {
            const DynamicMessage* existing = map_value.element(candidate).message();
            if (existing == nullptr) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            const FieldValue* existing_key = entry_key(*existing);
            if (existing_key != nullptr &&
                map_key_equal(*existing_key, *incoming_key, field.key_type)) {
                map_value.element(candidate).set_message(std::move(entry));
                return make_ok();
            }
        }
        if (map_value.element_count() >= MESSAGE_MAX_MAP_ENTRIES) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        const std::size_t position = map_value.element_count();
        map_value.add_element().set_message(std::move(entry));
        bucket.push_back(position);
        return make_ok();
    }
    // No index (a legacy group body, or a key type the digest cannot represent): the scan is
    // the correctness reference the indexed path is checked against.
    for (std::size_t index = 0; index < map_value.element_count(); ++index) {
        const DynamicMessage* existing = map_value.element(index).message();
        if (existing == nullptr) {
            return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
        }
        const FieldValue* existing_key = entry_key(*existing);
        if (existing_key != nullptr &&
            map_key_equal(*existing_key, *incoming_key, field.key_type)) {
            map_value.element(index).set_message(std::move(entry));
            return make_ok();
        }
    }
    if (map_value.element_count() >= MESSAGE_MAX_MAP_ENTRIES) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    map_value.add_element().set_message(std::move(entry));
    return make_ok();
}

// Clears every member of the active member's oneof group except the active
// member itself, so the serialized form carries a single oneof value.
inline void clear_oneof_siblings(const MessageDescriptor& descriptor, DynamicMessage& message,
                                 const FieldDescriptor& active) {
    const OneofDescriptor* oneof = descriptor.find_oneof(active.oneof_name);
    if (oneof == nullptr) {
        return;
    }
    for (std::size_t index = 0; index < oneof->member_count; ++index) {
        const std::uint32_t member_number = oneof->members[index];
        if (member_number == active.number) {
            continue;
        }
        FieldValue* sibling = message.mutable_field(member_number);
        if (sibling != nullptr) {
            sibling->clear();
        }
    }
}

// Wire type a concrete field uses. Group fields travel as START_GROUP/END_GROUP
// even though their FieldType is MESSAGE.
inline WireType field_wire_type(const FieldDescriptor& field) noexcept {
    return field.is_group ? WireType::START_GROUP : wire_type_of(field.type);
}

// Proto3 implicit-presence fields omit their zero value from the wire.
inline bool is_default_value(const FieldDescriptor& field, const FieldValue& value) noexcept {
    switch (field.type) {
        case FieldType::BOOL:
            return !value.as_bool();
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::ENUM:
            return value.as_int64() == 0;
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
            return value.as_uint64() == 0;
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
            return value.as_double() == 0.0;
        case FieldType::STRING:
        case FieldType::BYTES:
            return value.as_string_view().empty();
        case FieldType::MESSAGE:
        case FieldType::MAP:
            return value.message() == nullptr;
    }
    return false;
}

// Appends one nested message payload using LEN or group framing.
inline Expected<void> append_nested(const FieldDescriptor& field, const DynamicMessage& nested,
                                    Buffer& output, std::size_t depth) {
    if (field.is_group) {
        append_tag(field.number, WireType::START_GROUP, output);
        const Expected<void> encoded = encode_message_internal(nested, output, depth + 1);
        if (!encoded) {
            return encoded.error();
        }
        append_tag(field.number, WireType::END_GROUP, output);
        return make_ok();
    }
    Buffer encoded;
    const Expected<void> result = encode_message_internal(nested, encoded, depth + 1);
    if (!result) {
        return result.error();
    }
    append_tag(field.number, WireType::LENGTH_DELIMITED, output);
    ::tinyrpc::codec::internal::append_length_prefixed(encoded.view(), output);
    return make_ok();
}

// Appends the raw value of one field occurrence, without its tag.
inline Expected<void> append_scalar(const FieldDescriptor& field, const FieldValue& value,
                                    Buffer& output, std::size_t depth) {
    switch (field.type) {
        case FieldType::BOOL:
            ::tinyrpc::codec::internal::append_varint(value.as_bool() ? 1U : 0U, output);
            return make_ok();

        case FieldType::INT32:
        case FieldType::ENUM: {
            const std::int64_t raw = value.as_int64();
            if (raw < INT32_MIN || raw > INT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            const std::int32_t narrowed = static_cast<std::int32_t>(raw);
            ::tinyrpc::codec::internal::append_varint(
                static_cast<std::uint64_t>(static_cast<std::int64_t>(narrowed)), output);
            return make_ok();
        }

        case FieldType::INT64:
            ::tinyrpc::codec::internal::append_varint(static_cast<std::uint64_t>(value.as_int64()),
                                                      output);
            return make_ok();

        case FieldType::UINT32: {
            const std::uint64_t raw = value.as_uint64();
            if (raw > UINT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            ::tinyrpc::codec::internal::append_varint(raw, output);
            return make_ok();
        }

        case FieldType::UINT64:
            ::tinyrpc::codec::internal::append_varint(value.as_uint64(), output);
            return make_ok();

        case FieldType::SINT32: {
            const std::int64_t raw = value.as_int64();
            if (raw < INT32_MIN || raw > INT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            ::tinyrpc::codec::internal::append_varint(
                ::tinyrpc::codec::internal::zigzag_encode(static_cast<std::int32_t>(raw)), output);
            return make_ok();
        }

        case FieldType::SINT64:
            ::tinyrpc::codec::internal::append_varint(
                ::tinyrpc::codec::internal::zigzag_encode(value.as_int64()), output);
            return make_ok();

        case FieldType::FIXED32: {
            const std::uint64_t raw = value.as_uint64();
            if (raw > UINT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            append_fixed32(static_cast<std::uint32_t>(raw), output);
            return make_ok();
        }

        case FieldType::FIXED64:
            append_fixed64(value.as_uint64(), output);
            return make_ok();

        case FieldType::SFIXED32: {
            const std::int64_t raw = value.as_int64();
            if (raw < INT32_MIN || raw > INT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            append_fixed32(static_cast<std::uint32_t>(static_cast<std::int32_t>(raw)), output);
            return make_ok();
        }

        case FieldType::SFIXED64:
            append_fixed64(static_cast<std::uint64_t>(value.as_int64()), output);
            return make_ok();

        case FieldType::FLOAT:
            append_fixed32(float_to_bits(static_cast<float>(value.as_double())), output);
            return make_ok();

        case FieldType::DOUBLE:
            append_fixed64(double_to_bits(value.as_double()), output);
            return make_ok();

        case FieldType::STRING:
        case FieldType::BYTES: {
            // One read for both forms: a borrowed value names the request bytes the caller
            // still holds, an owning one names its own storage.
            const std::string_view text = value.as_string_view();
            if (text.size() > MESSAGE_MAX_STRING_BYTES) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            ::tinyrpc::codec::internal::append_length_prefixed(BufferView{text}, output);
            return make_ok();
        }

        case FieldType::MESSAGE:
        case FieldType::MAP: {
            const DynamicMessage* nested = value.message();
            if (nested == nullptr) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            Buffer encoded;
            const Expected<void> result = encode_message_internal(*nested, encoded, depth + 1);
            if (!result) {
                return result.error();
            }
            ::tinyrpc::codec::internal::append_length_prefixed(encoded.view(), output);
            return make_ok();
        }
    }
    return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
}

inline Expected<void> encode_message_internal(const DynamicMessage& message, Buffer& output,
                                              std::size_t depth) {
    if (depth > MESSAGE_MAX_NESTING_DEPTH) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const MessageDescriptor* descriptor = message.descriptor();
    if (descriptor == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    for (std::size_t index = 0; index < descriptor->field_count; ++index) {
        const FieldDescriptor& field = descriptor->fields[index];
        const FieldValue& value = message.field_at(index);
        if (field.number == 0 || field.number > MESSAGE_MAX_FIELD_NUMBER) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        if (field.type == FieldType::MAP) {
            const std::size_t count = value.element_count();
            if (count == 0) {
                continue;
            }
            if (count > MESSAGE_MAX_MAP_ENTRIES) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            for (std::size_t element = 0; element < count; ++element) {
                const DynamicMessage* entry = value.element(element).message();
                if (entry == nullptr) {
                    return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
                }
                Buffer encoded_entry;
                const Expected<void> encoded_entry_result =
                    encode_message_internal(*entry, encoded_entry, depth + 1);
                if (!encoded_entry_result) {
                    return encoded_entry_result.error();
                }
                append_tag(field.number, WireType::LENGTH_DELIMITED, output);
                ::tinyrpc::codec::internal::append_length_prefixed(encoded_entry.view(), output);
            }
            continue;
        }

        if (field.label == FieldLabel::REPEATED) {
            const std::size_t count = value.element_count();
            if (count == 0) {
                continue;
            }
            if (count > MESSAGE_MAX_REPEATED_ELEMENTS) {
                return ErrorCode::LIMIT_EXCEEDED;
            }

            if (field.packed && is_packable(field.type)) {
                Buffer packed;
                for (std::size_t element = 0; element < count; ++element) {
                    const Expected<void> appended =
                        append_scalar(field, value.element(element), packed, depth);
                    if (!appended) {
                        return appended.error();
                    }
                }
                append_tag(field.number, WireType::LENGTH_DELIMITED, output);
                ::tinyrpc::codec::internal::append_length_prefixed(packed.view(), output);
                continue;
            }

            if (field.type == FieldType::MESSAGE) {
                for (std::size_t element = 0; element < count; ++element) {
                    const DynamicMessage* nested = value.element(element).message();
                    if (nested == nullptr) {
                        return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
                    }
                    const Expected<void> appended = append_nested(field, *nested, output, depth);
                    if (!appended) {
                        return appended.error();
                    }
                }
                continue;
            }

            for (std::size_t element = 0; element < count; ++element) {
                append_tag(field.number, wire_type_of(field.type), output);
                const Expected<void> appended =
                    append_scalar(field, value.element(element), output, depth);
                if (!appended) {
                    return appended.error();
                }
            }
            continue;
        }

        if (!value.has_value()) {
            continue;
        }
        if (!field.explicit_presence && is_default_value(field, value)) {
            continue;
        }
        if (field.type == FieldType::MESSAGE) {
            const DynamicMessage* nested = value.message();
            if (nested == nullptr) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            const Expected<void> appended = append_nested(field, *nested, output, depth);
            if (!appended) {
                return appended.error();
            }
            continue;
        }
        append_tag(field.number, wire_type_of(field.type), output);
        const Expected<void> appended = append_scalar(field, value, output, depth);
        if (!appended) {
            return appended.error();
        }
    }
    for (const std::string& raw : message.unknown_fields()) {
        output.append(raw.data(), raw.size());
    }
    return make_ok();
}

inline Expected<void> validate_required_internal(const DynamicMessage& message, std::size_t depth) {
    if (depth > MESSAGE_MAX_NESTING_DEPTH) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const MessageDescriptor* descriptor = message.descriptor();
    if (descriptor == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    for (std::size_t index = 0; index < descriptor->field_count; ++index) {
        const FieldDescriptor& field = descriptor->fields[index];
        const FieldValue& value = message.field_at(index);
        const bool present = value.has_value() || value.element_count() != 0;

        if (field.label == FieldLabel::REQUIRED && !present) {
            return ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD;
        }
        if (field.type == FieldType::MAP) {
            if (field.message_type == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            for (std::size_t element = 0; element < value.element_count(); ++element) {
                const DynamicMessage* entry = value.element(element).message();
                if (entry == nullptr) {
                    return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
                }
                const Expected<void> validated = validate_required_internal(*entry, depth + 1);
                if (!validated) {
                    return validated.error();
                }
            }
            continue;
        }
        if (field.type == FieldType::MESSAGE) {
            if (field.message_type == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            if (field.label == FieldLabel::REPEATED) {
                for (std::size_t element = 0; element < value.element_count(); ++element) {
                    const DynamicMessage* nested = value.element(element).message();
                    if (nested == nullptr) {
                        return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
                    }
                    const Expected<void> validated = validate_required_internal(*nested, depth + 1);
                    if (!validated) {
                        return validated.error();
                    }
                }
            } else if (value.message() != nullptr) {
                const Expected<void> validated =
                    validate_required_internal(*value.message(), depth + 1);
                if (!validated) {
                    return validated.error();
                }
            }
        }
    }
    return make_ok();
}

inline Expected<void> read_varint_value(BufferView& input, std::uint64_t& value) {
    const Expected<std::size_t> consumed = ::tinyrpc::codec::internal::decode_varint(input, value);
    if (!consumed) {
        return consumed.error();
    }
    input = input.drop(consumed.value());
    return make_ok();
}

inline Expected<void> read_fixed32_value(BufferView& input, std::uint32_t& value) {
    if (input.size() < 4) {
        return ErrorCode::TRUNCATED;
    }
    value = ::tinyrpc::codec::internal::load_u32_le(input.data());
    input = input.drop(4);
    return make_ok();
}

inline Expected<void> read_fixed64_value(BufferView& input, std::uint64_t& value) {
    if (input.size() < 8) {
        return ErrorCode::TRUNCATED;
    }
    value = ::tinyrpc::codec::internal::load_u64_le(input.data());
    input = input.drop(8);
    return make_ok();
}

inline Expected<void> skip_field(WireType wire, BufferView& input, std::size_t depth = 0,
                                 std::uint32_t group_number = 0);

// Converts the three low tag bits to a WireType; false for reserved wire values 6/7.
inline bool wire_type_from_tag(std::uint8_t raw_wire, WireType& wire) noexcept {
    switch (raw_wire) {
        case 0:
            wire = WireType::VARINT;
            return true;
        case 1:
            wire = WireType::FIXED64;
            return true;
        case 2:
            wire = WireType::LENGTH_DELIMITED;
            return true;
        case 3:
            wire = WireType::START_GROUP;
            return true;
        case 4:
            wire = WireType::END_GROUP;
            return true;
        case 5:
            wire = WireType::FIXED32;
            return true;
        default:
            return false;
    }
}

inline Expected<void> skip_field(WireType wire, BufferView& input, std::size_t depth,
                                 std::uint32_t group_number) {
    switch (wire) {
        case WireType::VARINT: {
            std::uint64_t ignored = 0;
            return read_varint_value(input, ignored);
        }
        case WireType::FIXED64:
            if (input.size() < 8) {
                return ErrorCode::TRUNCATED;
            }
            input = input.drop(8);
            return make_ok();
        case WireType::FIXED32:
            if (input.size() < 4) {
                return ErrorCode::TRUNCATED;
            }
            input = input.drop(4);
            return make_ok();
        case WireType::LENGTH_DELIMITED: {
            BufferView ignored;
            const Expected<std::size_t> consumed =
                ::tinyrpc::codec::internal::decode_length_prefixed(
                    input, RPC_FRAME_MAX_PAYLOAD_SIZE, ignored);
            if (!consumed) {
                return consumed.error();
            }
            input = input.drop(consumed.value());
            return make_ok();
        }
        case WireType::START_GROUP: {
            if (depth + 1 > MESSAGE_MAX_NESTING_DEPTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            while (true) {
                if (input.empty()) {
                    return ErrorCode::TRUNCATED;
                }
                std::uint64_t tag = 0;
                const Expected<std::size_t> consumed =
                    ::tinyrpc::codec::internal::decode_varint(input, tag);
                if (!consumed) {
                    return consumed.error();
                }
                input = input.drop(consumed.value());
                const std::uint32_t number = static_cast<std::uint32_t>(tag >> 3U);
                if (number == 0 || number > MESSAGE_MAX_FIELD_NUMBER) {
                    return ErrorCode::MESSAGE_INVALID_TAG;
                }
                const std::uint8_t raw_wire = static_cast<std::uint8_t>(tag & 0x07U);
                if (raw_wire == 4) {
                    return (group_number == 0 || number == group_number)
                               ? make_ok()
                               : ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
                }
                WireType nested_wire = WireType::VARINT;
                if (!wire_type_from_tag(raw_wire, nested_wire)) {
                    return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
                }
                const std::uint32_t nested_group =
                    nested_wire == WireType::START_GROUP ? number : 0;
                const Expected<void> skipped =
                    skip_field(nested_wire, input, depth + 1, nested_group);
                if (!skipped) {
                    return skipped.error();
                }
            }
        }
        case WireType::END_GROUP:
            return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
    }
    return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
}

// Reads one field occurrence into out, consuming the value bytes from input.
inline Expected<void> read_value(const FieldDescriptor& field, BufferView& input, FieldValue& out,
                                 std::size_t depth) {
    switch (field.type) {
        case FieldType::BOOL: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            if (raw > 1U) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            out.set_bool(raw != 0);
            return make_ok();
        }

        case FieldType::INT32:
        case FieldType::ENUM: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_int64(truncate_to_int32(raw));
            return make_ok();
        }

        case FieldType::INT64: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_int64(bit_cast_int64(raw));
            return make_ok();
        }

        case FieldType::UINT32: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            if (raw > UINT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            out.set_uint64(raw);
            return make_ok();
        }

        case FieldType::UINT64: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_uint64(raw);
            return make_ok();
        }

        case FieldType::SINT32: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            if (raw > UINT32_MAX) {
                return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
            }
            out.set_int64(
                ::tinyrpc::codec::internal::zigzag_decode(static_cast<std::uint32_t>(raw)));
            return make_ok();
        }

        case FieldType::SINT64: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_varint_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_int64(::tinyrpc::codec::internal::zigzag_decode(raw));
            return make_ok();
        }

        case FieldType::FIXED32: {
            std::uint32_t raw = 0;
            const Expected<void> read = read_fixed32_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_uint64(raw);
            return make_ok();
        }

        case FieldType::SFIXED32: {
            std::uint32_t raw = 0;
            const Expected<void> read = read_fixed32_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_int64(truncate_to_int32(raw));
            return make_ok();
        }

        case FieldType::FLOAT: {
            std::uint32_t raw = 0;
            const Expected<void> read = read_fixed32_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_double(static_cast<double>(bits_to_float(raw)));
            return make_ok();
        }

        case FieldType::FIXED64: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_fixed64_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_uint64(raw);
            return make_ok();
        }

        case FieldType::SFIXED64: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_fixed64_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_int64(bit_cast_int64(raw));
            return make_ok();
        }

        case FieldType::DOUBLE: {
            std::uint64_t raw = 0;
            const Expected<void> read = read_fixed64_value(input, raw);
            if (!read) {
                return read.error();
            }
            out.set_double(bits_to_double(raw));
            return make_ok();
        }

        case FieldType::STRING:
        case FieldType::BYTES: {
            BufferView text;
            const Expected<std::size_t> consumed =
                ::tinyrpc::codec::internal::decode_length_prefixed(input, MESSAGE_MAX_STRING_BYTES,
                                                                   text);
            if (!consumed) {
                return consumed.error();
            }
            input = input.drop(consumed.value());
            if (field.borrowed) {
                // Names bytes inside the caller's buffer: decoding copies nothing, and the
                // value stays readable only as long as that buffer does.
                out.set_borrowed_string(text.as_string_view());
                return make_ok();
            }
            out.set_string(std::string(text.as_string_view()));
            return make_ok();
        }

        case FieldType::MESSAGE:
        case FieldType::MAP: {
            if (depth + 1 > MESSAGE_MAX_NESTING_DEPTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (field.message_type == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            BufferView encoded;
            const Expected<std::size_t> consumed =
                ::tinyrpc::codec::internal::decode_length_prefixed(
                    input, RPC_FRAME_MAX_PAYLOAD_SIZE, encoded);
            if (!consumed) {
                return consumed.error();
            }
            input = input.drop(consumed.value());

            auto nested = std::make_unique<DynamicMessage>(field.message_type);
            const Expected<void> decoded = decode_message_internal(encoded, *nested, depth + 1);
            if (!decoded) {
                return decoded.error();
            }
            out.set_message(std::move(nested));
            return make_ok();
        }
    }
    return ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH;
}

inline Expected<void> decode_fields_internal(BufferView& remaining, DynamicMessage& message,
                                             std::size_t depth, std::uint32_t group_end_number,
                                             MapIndexScratch* map_index) {
    if (depth > MESSAGE_MAX_NESTING_DEPTH) {
        return ErrorCode::LIMIT_EXCEEDED;
    }
    const MessageDescriptor* descriptor = message.descriptor();
    if (descriptor == nullptr) {
        return ErrorCode::INVALID_ARGUMENT;
    }

    while (!remaining.empty()) {
        const BufferView occurrence = remaining;
        std::uint64_t tag = 0;
        const Expected<std::size_t> consumed =
            ::tinyrpc::codec::internal::decode_varint(remaining, tag);
        if (!consumed) {
            return consumed.error();
        }
        remaining = remaining.drop(consumed.value());

        const std::uint32_t number = static_cast<std::uint32_t>(tag >> 3U);
        if (number == 0 || number > MESSAGE_MAX_FIELD_NUMBER) {
            return ErrorCode::MESSAGE_INVALID_TAG;
        }

        const std::uint8_t raw_wire = static_cast<std::uint8_t>(tag & 0x07U);
        if (raw_wire == 4) {
            if (group_end_number != 0 && number == group_end_number) {
                return make_ok();
            }
            return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
        }
        WireType wire = WireType::VARINT;
        if (!wire_type_from_tag(raw_wire, wire)) {
            return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
        }

        const FieldDescriptor* field = descriptor->find_field(number);
        if (field == nullptr) {
            const Expected<void> skipped = skip_field(wire, remaining, depth, number);
            if (!skipped) {
                return skipped.error();
            }
            const std::size_t raw_size = occurrence.size() - remaining.size();
            message.add_unknown_field(
                std::string(reinterpret_cast<const char*>(occurrence.data()), raw_size));
            continue;
        }
        if (wire == WireType::START_GROUP && !field->is_group) {
            return ErrorCode::MESSAGE_INVALID_WIRE_TYPE;
        }
        if (field->type == FieldType::MESSAGE && field->message_type == nullptr) {
            return ErrorCode::INVALID_ARGUMENT;
        }

        FieldValue* target = message.mutable_field(number);
        if (target == nullptr) {
            return ErrorCode::MESSAGE_INVALID_TAG;
        }

        if (field->type == FieldType::MAP) {
            if (wire != WireType::LENGTH_DELIMITED) {
                return ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH;
            }
            if (depth + 1 > MESSAGE_MAX_NESTING_DEPTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            if (field->message_type == nullptr) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            BufferView encoded;
            const Expected<std::size_t> consumed_length =
                ::tinyrpc::codec::internal::decode_length_prefixed(
                    remaining, RPC_FRAME_MAX_PAYLOAD_SIZE, encoded);
            if (!consumed_length) {
                return consumed_length.error();
            }
            remaining = remaining.drop(consumed_length.value());

            auto nested = std::make_unique<DynamicMessage>(field->message_type);
            const Expected<void> decoded = decode_message_internal(encoded, *nested, depth + 1);
            if (!decoded) {
                return decoded.error();
            }
            const Expected<void> upsert =
                upsert_map_entry(*target, *field, std::move(nested), map_index);
            if (!upsert) {
                return upsert.error();
            }
            continue;
        }

        if (field->label == FieldLabel::REPEATED && is_packable(field->type) &&
            wire == WireType::LENGTH_DELIMITED) {
            BufferView packed;
            const Expected<std::size_t> packed_size =
                ::tinyrpc::codec::internal::decode_length_prefixed(
                    remaining, RPC_FRAME_MAX_PAYLOAD_SIZE, packed);
            if (!packed_size) {
                return packed_size.error();
            }
            remaining = remaining.drop(packed_size.value());

            while (!packed.empty()) {
                if (target->element_count() >= MESSAGE_MAX_REPEATED_ELEMENTS) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                FieldValue element;
                const Expected<void> read = read_value(*field, packed, element, depth);
                if (!read) {
                    return read.error();
                }
                target->add_element(std::move(element));
            }
            continue;
        }

        if (field->is_group) {
            if (wire != WireType::START_GROUP) {
                return ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH;
            }
            if (depth + 1 > MESSAGE_MAX_NESTING_DEPTH) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            auto nested = std::make_unique<DynamicMessage>(field->message_type);
            const Expected<void> decoded =
                decode_fields_internal(remaining, *nested, depth + 1, field->number);
            if (!decoded) {
                return decoded.error();
            }
            if (field->label == FieldLabel::REPEATED) {
                if (target->element_count() >= MESSAGE_MAX_REPEATED_ELEMENTS) {
                    return ErrorCode::LIMIT_EXCEEDED;
                }
                FieldValue element;
                element.set_message(std::move(nested));
                target->add_element(std::move(element));
                continue;
            }
            if (!field->oneof_name.empty()) {
                clear_oneof_siblings(*descriptor, message, *field);
            }
            FieldValue value;
            value.set_message(std::move(nested));
            *target = std::move(value);
            continue;
        }

        if (wire != wire_type_of(field->type)) {
            return ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH;
        }

        if (field->label == FieldLabel::REPEATED) {
            if (target->element_count() >= MESSAGE_MAX_REPEATED_ELEMENTS) {
                return ErrorCode::LIMIT_EXCEEDED;
            }
            FieldValue element;
            const Expected<void> read = read_value(*field, remaining, element, depth);
            if (!read) {
                return read.error();
            }
            target->add_element(std::move(element));
            continue;
        }

        FieldValue value;
        const Expected<void> read = read_value(*field, remaining, value, depth);
        if (!read) {
            return read.error();
        }
        if (!field->oneof_name.empty()) {
            clear_oneof_siblings(*descriptor, message, *field);
        }
        *target = std::move(value);
    }
    if (group_end_number != 0) {
        return ErrorCode::TRUNCATED;
    }
    return make_ok();
}

inline Expected<void> decode_message_internal(BufferView input, DynamicMessage& message,
                                              std::size_t depth) {
    BufferView remaining = input;
    // Element positions are positions in this message's map fields, so the scratch cannot be
    // shared with a nested decode. An empty scratch allocates nothing, so a message without
    // maps pays one empty container and no heap traffic.
    MapIndexScratch map_index;
    return decode_fields_internal(remaining, message, depth, 0, &map_index);
}

}  // namespace detail

// Encodes a message onto the end of output. The message is validated first (required
// fields), and a failure part way through the fields leaves output exactly as long as it was
// found: a caller that reuses one buffer across calls never has to throw away a half written
// message, and never has to hand in a buffer it has not cleared itself.
inline Expected<void> encode_message(const DynamicMessage& message, Buffer& output) {
    const Expected<void> validated = detail::validate_required_internal(message, 0);
    if (!validated) {
        return validated.error();
    }

    // Written straight into output rather than into a buffer of its own. The copy cost one
    // allocation per growth step plus a full pass over the encoded bytes, and the savepoint
    // below buys back the only thing it was paying for.
    const std::size_t savepoint = output.size();
    const Expected<void> result = detail::encode_message_internal(message, output, 0);
    if (!result) {
        output.resize(savepoint);
        return result.error();
    }
    return make_ok();
}

// Decodes one message from input and validates its required fields.
inline Expected<void> decode_message(BufferView input, DynamicMessage& message) {
    const Expected<void> decoded = detail::decode_message_internal(input, message, 0);
    if (!decoded) {
        return decoded.error();
    }
    return detail::validate_required_internal(message, 0);
}

inline Expected<void> validate_required(const DynamicMessage& message) {
    return detail::validate_required_internal(message, 0);
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_BINARY_CODEC_HPP
