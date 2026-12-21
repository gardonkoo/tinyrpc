#include <cstddef>
#include <iterator>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "tinyrpc/error_code.hpp"

namespace {

using tinyrpc::ErrorCode;
using tinyrpc::is_error;
using tinyrpc::is_ok;
using tinyrpc::to_string;

// Every enumerator with the spelling to_string() has to answer. Keeping the
// table here means an added code without a name fails this test instead of
// reaching a log line as "UNKNOWN_ERROR".
struct NamedCode {
    ErrorCode code;
    std::string_view name;
};

constexpr NamedCode kNamedCodes[] = {
    {ErrorCode::OK, "OK"},
    {ErrorCode::INVALID_ARGUMENT, "INVALID_ARGUMENT"},
    {ErrorCode::OUT_OF_RANGE, "OUT_OF_RANGE"},
    {ErrorCode::NOT_FOUND, "NOT_FOUND"},
    {ErrorCode::ALREADY_EXISTS, "ALREADY_EXISTS"},
    {ErrorCode::NOT_SUPPORTED, "NOT_SUPPORTED"},
    {ErrorCode::RESOURCE_EXHAUSTED, "RESOURCE_EXHAUSTED"},
    {ErrorCode::INTERNAL_ERROR, "INTERNAL_ERROR"},
    {ErrorCode::BUFFER_TOO_SMALL, "BUFFER_TOO_SMALL"},
    {ErrorCode::TRUNCATED, "TRUNCATED"},
    {ErrorCode::MALFORMED_VARINT, "MALFORMED_VARINT"},
    {ErrorCode::VALUE_OVERFLOW, "VALUE_OVERFLOW"},
    {ErrorCode::LIMIT_EXCEEDED, "LIMIT_EXCEEDED"},
    {ErrorCode::PARSE_ERROR, "PARSE_ERROR"},
    {ErrorCode::MALFORMED_FRAME, "MALFORMED_FRAME"},
    {ErrorCode::UNSUPPORTED_FRAME_TYPE, "UNSUPPORTED_FRAME_TYPE"},
    {ErrorCode::UNSUPPORTED_VERSION, "UNSUPPORTED_VERSION"},
    {ErrorCode::CONFIG_PARSE_ERROR, "CONFIG_PARSE_ERROR"},
    {ErrorCode::CONFIG_KEY_NOT_FOUND, "CONFIG_KEY_NOT_FOUND"},
    {ErrorCode::CONFIG_VALUE_OUT_OF_RANGE, "CONFIG_VALUE_OUT_OF_RANGE"},
    {ErrorCode::CONFIG_READ_ONLY, "CONFIG_READ_ONLY"},
    {ErrorCode::CONFIG_TYPE_MISMATCH, "CONFIG_TYPE_MISMATCH"},
    {ErrorCode::CONNECTION_CLOSED, "CONNECTION_CLOSED"},
    {ErrorCode::CONNECTION_TIMEOUT, "CONNECTION_TIMEOUT"},
    {ErrorCode::IO_ERROR, "IO_ERROR"},
    {ErrorCode::ADDRESS_IN_USE, "ADDRESS_IN_USE"},
    {ErrorCode::ADDRESS_INVALID, "ADDRESS_INVALID"},
    {ErrorCode::WOULD_BLOCK, "WOULD_BLOCK"},
    {ErrorCode::TLS_ALPN_MISMATCH, "TLS_ALPN_MISMATCH"},
    {ErrorCode::SERVICE_NOT_FOUND, "SERVICE_NOT_FOUND"},
    {ErrorCode::METHOD_NOT_FOUND, "METHOD_NOT_FOUND"},
    {ErrorCode::DEADLINE_EXCEEDED, "DEADLINE_EXCEEDED"},
    {ErrorCode::OVERLOADED, "OVERLOADED"},
    {ErrorCode::CIRCUIT_OPEN, "CIRCUIT_OPEN"},
    {ErrorCode::NO_AVAILABLE_BACKEND, "NO_AVAILABLE_BACKEND"},
    {ErrorCode::RPC_CANCELLED, "RPC_CANCELLED"},
    {ErrorCode::MESSAGE_INVALID_TAG, "MESSAGE_INVALID_TAG"},
    {ErrorCode::MESSAGE_INVALID_WIRE_TYPE, "MESSAGE_INVALID_WIRE_TYPE"},
    {ErrorCode::MESSAGE_WIRE_TYPE_MISMATCH, "MESSAGE_WIRE_TYPE_MISMATCH"},
    {ErrorCode::MESSAGE_MISSING_REQUIRED_FIELD, "MESSAGE_MISSING_REQUIRED_FIELD"},
    {ErrorCode::MESSAGE_VALUE_TYPE_MISMATCH, "MESSAGE_VALUE_TYPE_MISMATCH"},
    {ErrorCode::IDL_SYNTAX_ERROR, "IDL_SYNTAX_ERROR"},
    {ErrorCode::IDL_DUPLICATE_SYMBOL, "IDL_DUPLICATE_SYMBOL"},
    {ErrorCode::IDL_UNKNOWN_TYPE, "IDL_UNKNOWN_TYPE"},
    {ErrorCode::IDL_INVALID_FIELD_NUMBER, "IDL_INVALID_FIELD_NUMBER"},
    {ErrorCode::IDL_DUPLICATE_FIELD, "IDL_DUPLICATE_FIELD"},
    {ErrorCode::IDL_CYCLIC_MESSAGE, "IDL_CYCLIC_MESSAGE"},
    {ErrorCode::IDL_INVALID_MAP_KEY_TYPE, "IDL_INVALID_MAP_KEY_TYPE"},
    {ErrorCode::IDL_INVALID_ONEOF_MEMBER, "IDL_INVALID_ONEOF_MEMBER"},
    {ErrorCode::IDL_RESERVED_CONFLICT, "IDL_RESERVED_CONFLICT"},
    {ErrorCode::IDL_IMPORT_FAILED, "IDL_IMPORT_FAILED"},
    {ErrorCode::IDL_DUPLICATE_ENUM_VALUE, "IDL_DUPLICATE_ENUM_VALUE"},
    {ErrorCode::IDL_INVALID_ENUM_VALUE, "IDL_INVALID_ENUM_VALUE"},
    {ErrorCode::LOG_SINK_OPEN_FAILED, "LOG_SINK_OPEN_FAILED"},
    {ErrorCode::THREAD_POOL_NOT_RUNNING, "THREAD_POOL_NOT_RUNNING"},
    {ErrorCode::MEMORY_POOL_INVALID_BLOCK, "MEMORY_POOL_INVALID_BLOCK"},
    {ErrorCode::SOCKET_IO_ERROR, "SOCKET_IO_ERROR"},
    {ErrorCode::HTTP_MALFORMED_REQUEST, "HTTP_MALFORMED_REQUEST"},
    {ErrorCode::HTTP_HEADER_TOO_LARGE, "HTTP_HEADER_TOO_LARGE"},
    {ErrorCode::HTTP_BODY_TOO_LARGE, "HTTP_BODY_TOO_LARGE"},
    {ErrorCode::HTTP_METHOD_NOT_ALLOWED, "HTTP_METHOD_NOT_ALLOWED"},
    {ErrorCode::HTTP_TOO_MANY_HEADERS, "HTTP_TOO_MANY_HEADERS"},
    {ErrorCode::HTTP_CONNECTION_REFUSED, "HTTP_CONNECTION_REFUSED"},
    {ErrorCode::HTTP_PROTOCOL_UNSUPPORTED, "HTTP_PROTOCOL_UNSUPPORTED"},
    {ErrorCode::HTTP_PARTIAL_RESPONSE, "HTTP_PARTIAL_RESPONSE"},
    {ErrorCode::HTTP_MALFORMED_RESPONSE, "HTTP_MALFORMED_RESPONSE"},
    {ErrorCode::HTTP_TOO_MANY_REDIRECTS, "HTTP_TOO_MANY_REDIRECTS"},
    {ErrorCode::HTTP2_MALFORMED_FRAME, "HTTP2_MALFORMED_FRAME"},
    {ErrorCode::HTTP2_PROTOCOL_ERROR, "HTTP2_PROTOCOL_ERROR"},
    {ErrorCode::HTTP2_COMPRESSION_ERROR, "HTTP2_COMPRESSION_ERROR"},
    {ErrorCode::HTTP2_STREAM_ERROR, "HTTP2_STREAM_ERROR"},
    {ErrorCode::GRPC_INVALID_MESSAGE, "GRPC_INVALID_MESSAGE"},
    {ErrorCode::GRPC_UNSUPPORTED_CONTENT_TYPE, "GRPC_UNSUPPORTED_CONTENT_TYPE"},
    {ErrorCode::HTTP_REDIRECT_CROSS_ORIGIN, "HTTP_REDIRECT_CROSS_ORIGIN"},
};

TEST(ErrorCodeTest, EveryCodeHasItsOwnName) {
    for (const NamedCode& named : kNamedCodes) {
        SCOPED_TRACE(named.name);
        EXPECT_EQ(to_string(named.code), named.name);
    }
}

TEST(ErrorCodeTest, NamesAreUnique) {
    for (std::size_t i = 0; i < std::size(kNamedCodes); ++i) {
        for (std::size_t j = i + 1; j < std::size(kNamedCodes); ++j) {
            ASSERT_NE(kNamedCodes[i].code, kNamedCodes[j].code)
                << kNamedCodes[i].name << " and " << kNamedCodes[j].name << " share a value";
            ASSERT_NE(kNamedCodes[i].name, kNamedCodes[j].name)
                << "two codes answer " << kNamedCodes[i].name;
        }
    }
}

TEST(ErrorCodeTest, ValuesNobodyDefinedReadAsUnknown) {
    EXPECT_EQ(to_string(static_cast<ErrorCode>(9999)), "UNKNOWN_ERROR");
    EXPECT_EQ(to_string(static_cast<ErrorCode>(0xFFFF)), "UNKNOWN_ERROR");
}

TEST(ErrorCodeTest, OkIsTheOnlySuccess) {
    EXPECT_TRUE(is_ok(ErrorCode::OK));
    EXPECT_FALSE(is_error(ErrorCode::OK));
    for (const NamedCode& named : kNamedCodes) {
        if (named.code == ErrorCode::OK) {
            continue;
        }
        SCOPED_TRACE(named.name);
        EXPECT_FALSE(is_ok(named.code));
        EXPECT_TRUE(is_error(named.code));
    }
}

}  // namespace
