#ifndef TINYRPC_IDL_FIELD_TYPE_HPP
#define TINYRPC_IDL_FIELD_TYPE_HPP

#include <cstdint>

// Windows headers define OPTIONAL / REQUIRED as sal annotations, which would
// expand the FieldLabel enumerators below into invalid syntax.
#if defined(OPTIONAL)
#undef OPTIONAL
#endif
#if defined(REQUIRED)
#undef REQUIRED
#endif

namespace tinyrpc::idl {

// Field types supported by the message codec. The set mirrors the scalar types
// of the IDL: signed / unsigned integers, zigzag signed integers, fixed width
// integers, IEEE-754 floating point, strings, byte blobs, enums and nested
// messages. Repeated fields use FieldLabel::REPEATED instead of a separate type.
enum class FieldType : std::uint8_t {
    BOOL,
    INT32,
    INT64,
    UINT32,
    UINT64,
    SINT32,
    SINT64,
    FIXED32,
    FIXED64,
    SFIXED32,
    SFIXED64,
    FLOAT,
    DOUBLE,
    STRING,
    BYTES,
    ENUM,
    MESSAGE,
    // Map field: encoded as repeated synthetic entry messages. The entry has
    // key = 1 and value = 2; the key/value scalar types live in the descriptor.
    MAP,
};

// Proto-style presence labels.
//   OPTIONAL  absent unless explicitly set, never encoded when absent
//   REQUIRED  must be present, validated on encode and decode
//   REPEATED  zero or more elements, numeric types may be packed
enum class FieldLabel : std::uint8_t { OPTIONAL, REQUIRED, REPEATED };

// Wire representation of a field, encoded in the low three bits of the tag.
enum class WireType : std::uint8_t {
    VARINT = 0,
    FIXED64 = 1,
    LENGTH_DELIMITED = 2,
    START_GROUP = 3,
    END_GROUP = 4,
    FIXED32 = 5,
};

constexpr bool is_group_wire(WireType wire) noexcept {
    return wire == WireType::START_GROUP || wire == WireType::END_GROUP;
}

constexpr bool is_packable(FieldType type) noexcept {
    switch (type) {
        case FieldType::BOOL:
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
        case FieldType::ENUM:
            return true;
        case FieldType::STRING:
        case FieldType::BYTES:
        case FieldType::MESSAGE:
        case FieldType::MAP:
            return false;
    }
    return false;
}

// Scalar types allowed as map keys. Messages, enums, bytes, floating point and
// nested maps are rejected, mirroring the protobuf map key restriction.
constexpr bool is_map_key_type(FieldType type) noexcept {
    switch (type) {
        case FieldType::BOOL:
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::FIXED32:
        case FieldType::FIXED64:
        case FieldType::SFIXED32:
        case FieldType::SFIXED64:
        case FieldType::STRING:
            return true;
        case FieldType::BYTES:
        case FieldType::FLOAT:
        case FieldType::DOUBLE:
        case FieldType::ENUM:
        case FieldType::MESSAGE:
        case FieldType::MAP:
            return false;
    }
    return false;
}

constexpr WireType wire_type_of(FieldType type) noexcept {
    switch (type) {
        case FieldType::BOOL:
        case FieldType::INT32:
        case FieldType::INT64:
        case FieldType::UINT32:
        case FieldType::UINT64:
        case FieldType::SINT32:
        case FieldType::SINT64:
        case FieldType::ENUM:
            return WireType::VARINT;
        case FieldType::FIXED64:
        case FieldType::SFIXED64:
        case FieldType::DOUBLE:
            return WireType::FIXED64;
        case FieldType::FIXED32:
        case FieldType::SFIXED32:
        case FieldType::FLOAT:
            return WireType::FIXED32;
        case FieldType::STRING:
        case FieldType::BYTES:
        case FieldType::MESSAGE:
        case FieldType::MAP:
            return WireType::LENGTH_DELIMITED;
    }
    return WireType::VARINT;
}

constexpr bool is_fixed64(FieldType type) noexcept {
    return type == FieldType::FIXED64 || type == FieldType::SFIXED64 || type == FieldType::DOUBLE;
}

constexpr bool is_fixed32(FieldType type) noexcept {
    return type == FieldType::FIXED32 || type == FieldType::SFIXED32 || type == FieldType::FLOAT;
}

}  // namespace tinyrpc::idl

#endif  // TINYRPC_IDL_FIELD_TYPE_HPP
