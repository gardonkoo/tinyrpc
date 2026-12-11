#include <cstddef>
#include <cstdint>

#include "tinyrpc/idl/binary_codec.hpp"
#include "tinyrpc/idl/descriptor.hpp"
#include "tinyrpc/idl/dynamic_message.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace {

using tinyrpc::idl::FieldDescriptor;
using tinyrpc::idl::FieldLabel;
using tinyrpc::idl::FieldType;
using tinyrpc::idl::MessageDescriptor;

const MessageDescriptor& payload_descriptor() {
    static const FieldDescriptor fields[] = {
        {"id", 1, FieldType::SINT64, FieldLabel::OPTIONAL, false, nullptr},
        {"text", 2, FieldType::STRING, FieldLabel::OPTIONAL, false, nullptr},
        {"ratio", 3, FieldType::DOUBLE, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"FuzzPayload", fields, 3};
    return descriptor;
}

const MessageDescriptor& envelope_descriptor() {
    static const FieldDescriptor fields[] = {
        {"flag", 1, FieldType::BOOL, FieldLabel::OPTIONAL, false, nullptr},
        {"count", 2, FieldType::UINT64, FieldLabel::OPTIONAL, false, nullptr},
        {"payload", 3, FieldType::MESSAGE, FieldLabel::OPTIONAL, false, &payload_descriptor()},
        {"items", 4, FieldType::INT32, FieldLabel::REPEATED, true, nullptr},
        {"names", 5, FieldType::STRING, FieldLabel::REPEATED, false, nullptr},
        {"blob", 6, FieldType::BYTES, FieldLabel::OPTIONAL, false, nullptr},
    };
    static const MessageDescriptor descriptor{"FuzzEnvelope", fields, 6};
    return descriptor;
}

}  // namespace

// Fuzz entry point for the descriptor driven message decoder. Accepted input is
// re-encoded so the encoder is also exercised with hostile field values.
extern "C" int tinyrpc_fuzz_one_input(const std::uint8_t* data, std::size_t size) {
    const tinyrpc::BufferView input(data, size);

    tinyrpc::idl::DynamicMessage message(&envelope_descriptor());
    const auto decoded = tinyrpc::idl::decode_message(input, message);
    if (!decoded) {
        return 0;
    }

    tinyrpc::Buffer reencoded;
    (void)tinyrpc::idl::encode_message(message, reencoded);
    return 0;
}
