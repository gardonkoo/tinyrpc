#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/http2/grpc.hpp"
#include "tinyrpc/util/buffer.hpp"
#include "tinyrpc/util/buffer_view.hpp"

#include <gtest/gtest.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef TINYRPC_CONFORMANCE_FIXTURE_DIR
#error "TINYRPC_CONFORMANCE_FIXTURE_DIR must name the shared fixture directory"
#endif

// Runs the language-independent conformance fixtures through the installed public
// surface. The translation unit includes no internal header, so a fixture vector can
// only pass if the public API and the wire bytes agree.
namespace conformance_fixture_test {

using tinyrpc::Buffer;
using tinyrpc::BufferView;
using tinyrpc::ErrorCode;

struct FixtureCase {
    std::size_t line = 0;
    std::string name;
    std::string operation;
    std::string input;
    std::string expectation;
};

using Fields = std::vector<std::pair<std::string, std::string>>;

std::string_view trim(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() && (text[begin] == ' ' || text[begin] == '\t' ||
                                   text[begin] == '\r' || text[begin] == '\n')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                           text[end - 1] == '\n')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

bool split_fields_line(std::string_view line, FixtureCase& out, std::string& error) {
    const std::size_t first = line.find('|');
    if (first == std::string_view::npos) {
        error = "expected four pipe-separated fields";
        return false;
    }
    const std::size_t second = line.find('|', first + 1);
    if (second == std::string_view::npos) {
        error = "expected four pipe-separated fields";
        return false;
    }
    const std::size_t third = line.find('|', second + 1);
    if (third == std::string_view::npos) {
        error = "expected four pipe-separated fields";
        return false;
    }
    if (line.find('|', third + 1) != std::string_view::npos) {
        error = "unexpected extra pipe separator";
        return false;
    }
    out.name = std::string(trim(line.substr(0, first)));
    out.operation = std::string(trim(line.substr(first + 1, second - first - 1)));
    out.input = std::string(trim(line.substr(second + 1, third - second - 1)));
    out.expectation = std::string(trim(line.substr(third + 1)));
    if (out.name.empty() || out.operation.empty() || out.input.empty() || out.expectation.empty()) {
        error = "fixture fields must not be empty";
        return false;
    }
    return true;
}

bool load_fixture(const char* filename, std::vector<FixtureCase>& cases, std::string& error) {
    const std::string path = std::string(TINYRPC_CONFORMANCE_FIXTURE_DIR) + "/" + filename;
    std::ifstream input(path);
    if (!input.is_open()) {
        error = "cannot open fixture file: " + path;
        return false;
    }
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        const std::string_view trimmed = trim(line);
        if (trimmed.empty() || trimmed.front() == '#') {
            continue;
        }
        FixtureCase item;
        item.line = line_number;
        std::string line_error;
        if (!split_fields_line(trimmed, item, line_error)) {
            error = path + ":" + std::to_string(line_number) + ": " + line_error;
            return false;
        }
        cases.push_back(std::move(item));
    }
    if (input.bad()) {
        error = "failed while reading fixture file: " + path;
        return false;
    }
    return true;
}

int hex_digit(char value) {
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

bool parse_bytes(std::string_view spec, std::vector<std::uint8_t>& output, std::string& error) {
    output.clear();
    if (spec.rfind("hex:", 0) == 0) {
        const std::string_view digits = spec.substr(4);
        if (digits.size() % 2 != 0) {
            error = "hex byte string must have an even number of digits";
            return false;
        }
        output.reserve(digits.size() / 2);
        for (std::size_t index = 0; index < digits.size(); index += 2) {
            const int high = hex_digit(digits[index]);
            const int low = hex_digit(digits[index + 1]);
            if (high < 0 || low < 0) {
                error = "invalid hex digit at offset " + std::to_string(index);
                return false;
            }
            output.push_back(static_cast<std::uint8_t>((high << 4) | low));
        }
        return true;
    }
    if (spec.rfind("text:", 0) == 0) {
        const std::string_view text = spec.substr(5);
        for (std::size_t index = 0; index < text.size(); ++index) {
            const char character = text[index];
            if (character != '\\') {
                output.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(character)));
                continue;
            }
            if (++index >= text.size()) {
                error = "trailing backslash in text byte string";
                return false;
            }
            const char escape = text[index];
            switch (escape) {
                case 'r':
                    output.push_back(0x0DU);
                    break;
                case 'n':
                    output.push_back(0x0AU);
                    break;
                case 't':
                    output.push_back(0x09U);
                    break;
                case '\\':
                    output.push_back(static_cast<std::uint8_t>('\\'));
                    break;
                case 'x': {
                    if (index + 2 >= text.size()) {
                        error = "short \\x escape in text byte string";
                        return false;
                    }
                    const int high = hex_digit(text[index + 1]);
                    const int low = hex_digit(text[index + 2]);
                    if (high < 0 || low < 0) {
                        error = "invalid \\x escape in text byte string";
                        return false;
                    }
                    output.push_back(static_cast<std::uint8_t>((high << 4) | low));
                    index += 2;
                    break;
                }
                default:
                    error = std::string("unknown text escape: \\") + escape;
                    return false;
            }
        }
        return true;
    }
    error = "byte field must start with hex: or text:";
    return false;
}

std::string to_hex(std::string_view bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char character : bytes) {
        const auto value = static_cast<unsigned char>(character);
        out.push_back(digits[(value >> 4U) & 0x0FU]);
        out.push_back(digits[value & 0x0FU]);
    }
    return out;
}

std::vector<std::uint8_t> to_vector(BufferView view) {
    if (view.size() == 0) {
        return {};
    }
    return std::vector<std::uint8_t>(view.data(), view.data() + view.size());
}

bool parse_u64(std::string_view text, std::uint64_t& value) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t result = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        const auto digit = static_cast<std::uint64_t>(character - '0');
        if (result > (UINT64_MAX - digit) / 10U) {
            return false;
        }
        result = result * 10U + digit;
    }
    value = result;
    return true;
}

bool parse_fields(std::string_view text, Fields& fields, std::string& error) {
    fields.clear();
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t separator = text.find(';', start);
        const std::string_view token = separator == std::string_view::npos
                                           ? text.substr(start)
                                           : text.substr(start, separator - start);
        if (token.empty()) {
            error = "empty key=value field";
            return false;
        }
        const std::size_t equals = token.find('=');
        if (equals == std::string_view::npos || equals == 0) {
            error = "expected key=value field";
            return false;
        }
        fields.emplace_back(std::string(token.substr(0, equals)),
                            std::string(token.substr(equals + 1)));
        if (separator == std::string_view::npos) {
            break;
        }
        start = separator + 1;
    }
    return true;
}

bool find_field(const Fields& fields, std::string_view key, std::string& value) {
    for (const auto& field : fields) {
        if (field.first == key) {
            value = field.second;
            return true;
        }
    }
    return false;
}

bool require_u64_field(const Fields& fields, std::string_view key, std::uint64_t& value) {
    std::string text;
    return find_field(fields, key, text) && parse_u64(text, value);
}

bool error_code_from_name(std::string_view name, ErrorCode& code) {
    static constexpr std::pair<std::string_view, ErrorCode> table[] = {
        {"OK", ErrorCode::OK},
        {"INVALID_ARGUMENT", ErrorCode::INVALID_ARGUMENT},
        {"TRUNCATED", ErrorCode::TRUNCATED},
        {"LIMIT_EXCEEDED", ErrorCode::LIMIT_EXCEEDED},
        {"MALFORMED_FRAME", ErrorCode::MALFORMED_FRAME},
        {"SERVICE_NOT_FOUND", ErrorCode::SERVICE_NOT_FOUND},
        {"ALREADY_EXISTS", ErrorCode::ALREADY_EXISTS},
        {"UNAUTHENTICATED", ErrorCode::UNAUTHENTICATED},
        {"PERMISSION_DENIED", ErrorCode::PERMISSION_DENIED},
        {"DEADLINE_EXCEEDED", ErrorCode::DEADLINE_EXCEEDED},
        {"RPC_CANCELLED", ErrorCode::RPC_CANCELLED},
        {"NO_AVAILABLE_BACKEND", ErrorCode::NO_AVAILABLE_BACKEND},
        {"NOT_SUPPORTED", ErrorCode::NOT_SUPPORTED},
        {"INTERNAL_ERROR", ErrorCode::INTERNAL_ERROR},
    };
    for (const auto& entry : table) {
        if (entry.first == name) {
            code = entry.second;
            return true;
        }
    }
    return false;
}

void expect_bytes_match(const std::vector<std::uint8_t>& actual, std::string_view expectation) {
    std::vector<std::uint8_t> expected;
    std::string error;
    ASSERT_TRUE(parse_bytes(expectation, expected, error)) << error;
    EXPECT_EQ(actual, expected)
        << "actual="
        << to_hex(std::string_view(reinterpret_cast<const char*>(actual.data()), actual.size()));
}

void run_native_case(const FixtureCase& item) {
    if (item.operation == "frame_roundtrip") {
        std::vector<std::uint8_t> bytes;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, bytes, error)) << error;
        const auto decoded = tinyrpc::codec::decode_frame(BufferView(bytes.data(), bytes.size()));
        if (item.expectation == "ok") {
            ASSERT_TRUE(decoded.has_value()) << tinyrpc::to_string(decoded.error());
            Buffer encoded;
            const auto reencoded = tinyrpc::codec::encode_frame(
                decoded->header, decoded->metadata, decoded->service_name, decoded->method_name,
                decoded->payload, encoded);
            ASSERT_TRUE(reencoded.has_value()) << tinyrpc::to_string(reencoded.error());
            EXPECT_EQ(to_vector(encoded.view()), bytes);
        } else {
            ASSERT_FALSE(decoded.has_value());
            EXPECT_EQ(std::string(tinyrpc::to_string(decoded.error())), item.expectation);
        }
        return;
    }

    if (item.operation == "header_encode") {
        Fields fields;
        std::string error;
        ASSERT_TRUE(parse_fields(item.input, fields, error)) << error;
        std::uint64_t type = 0;
        std::uint64_t flags = 0;
        std::uint64_t status = 0;
        std::uint64_t request_id = 0;
        std::uint64_t frame_size = 0;
        ASSERT_TRUE(require_u64_field(fields, "type", type));
        ASSERT_TRUE(require_u64_field(fields, "flags", flags));
        ASSERT_TRUE(require_u64_field(fields, "status", status));
        ASSERT_TRUE(require_u64_field(fields, "request_id", request_id));
        ASSERT_TRUE(require_u64_field(fields, "frame_size", frame_size));
        ASSERT_LE(type, 0xFFU);
        ASSERT_LE(flags, 0xFFU);
        ASSERT_LE(status, 0xFFU);
        ASSERT_LE(frame_size, 0xFFFFFFFFULL);
        tinyrpc::codec::FrameHeader header;
        header.type = static_cast<tinyrpc::codec::MessageType>(type);
        header.flags = static_cast<std::uint8_t>(flags);
        header.status = static_cast<tinyrpc::codec::RpcStatus>(status);
        header.request_id = request_id;
        header.frame_size = static_cast<std::uint32_t>(frame_size);
        std::array<std::uint8_t, tinyrpc::RPC_FRAME_HEADER_SIZE> bytes{};
        tinyrpc::codec::encode_frame_header(header, bytes.data());
        expect_bytes_match(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), item.expectation);
        return;
    }

    if (item.operation == "window_update_encode") {
        std::uint64_t credit = 0;
        ASSERT_TRUE(parse_u64(item.input, credit));
        ASSERT_LE(credit, 0xFFFFFFFFULL);
        std::array<std::uint8_t, tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE> bytes{};
        tinyrpc::codec::encode_window_update(static_cast<std::uint32_t>(credit), bytes.data());
        expect_bytes_match(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), item.expectation);
        return;
    }

    if (item.operation == "window_update_decode") {
        std::vector<std::uint8_t> bytes;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, bytes, error)) << error;
        ASSERT_EQ(bytes.size(), tinyrpc::RPC_STREAM_WINDOW_UPDATE_PAYLOAD_SIZE);
        const std::uint32_t credit =
            tinyrpc::codec::decode_window_update(BufferView(bytes.data(), bytes.size()));
        EXPECT_EQ(std::to_string(credit), item.expectation);
        return;
    }

    if (item.operation == "negotiation_encode") {
        Fields fields;
        std::string error;
        ASSERT_TRUE(parse_fields(item.input, fields, error)) << error;
        std::uint64_t min = 0;
        std::uint64_t max = 0;
        std::uint64_t features = 0;
        ASSERT_TRUE(require_u64_field(fields, "min", min));
        ASSERT_TRUE(require_u64_field(fields, "max", max));
        ASSERT_TRUE(require_u64_field(fields, "features", features));
        ASSERT_LE(min, 0xFFFFU);
        ASSERT_LE(max, 0xFFFFU);
        ASSERT_LE(features, 0xFFFFFFFFULL);
        tinyrpc::codec::Negotiation negotiation;
        negotiation.range = tinyrpc::codec::ProtocolVersionRange{static_cast<std::uint16_t>(min),
                                                                 static_cast<std::uint16_t>(max)};
        negotiation.features = static_cast<std::uint32_t>(features);
        std::array<std::uint8_t, tinyrpc::RPC_PING_PAYLOAD_SIZE> bytes{};
        tinyrpc::codec::encode_negotiation(negotiation, bytes.data());
        expect_bytes_match(std::vector<std::uint8_t>(bytes.begin(), bytes.end()), item.expectation);
        return;
    }

    if (item.operation == "negotiation_decode") {
        std::vector<std::uint8_t> bytes;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, bytes, error)) << error;
        const auto negotiation =
            tinyrpc::codec::decode_negotiation(BufferView(bytes.data(), bytes.size()));
        if (negotiation.has_value()) {
            EXPECT_EQ("min=" + std::to_string(negotiation->range.min) +
                          ";max=" + std::to_string(negotiation->range.max) +
                          ";features=" + std::to_string(negotiation->features),
                      item.expectation);
        } else {
            EXPECT_EQ(std::string(tinyrpc::to_string(negotiation.error())), item.expectation);
        }
        return;
    }

    ADD_FAILURE() << "unknown native operation: " << item.operation;
}

void run_grpc_case(const FixtureCase& item) {
    using namespace tinyrpc::http2;

    if (item.operation == "grpc_encode_message") {
        std::vector<std::uint8_t> input;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, input, error)) << error;
        const std::string encoded = encode_grpc_message(BufferView(input.data(), input.size()));
        expect_bytes_match(std::vector<std::uint8_t>(encoded.begin(), encoded.end()),
                           item.expectation);
        return;
    }

    if (item.operation == "grpc_prefix_decode") {
        std::vector<std::uint8_t> input;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, input, error)) << error;
        const auto prefix = parse_grpc_prefix(BufferView(input.data(), input.size()));
        if (item.expectation.rfind("ok;", 0) == 0) {
            ASSERT_TRUE(prefix.has_value()) << tinyrpc::to_string(prefix.error());
            Fields fields;
            ASSERT_TRUE(parse_fields(std::string_view(item.expectation).substr(3), fields, error))
                << error;
            std::string compressed;
            std::string length;
            ASSERT_TRUE(find_field(fields, "compressed", compressed));
            ASSERT_TRUE(find_field(fields, "length", length));
            EXPECT_EQ(prefix->compressed ? "1" : "0", compressed);
            EXPECT_EQ(std::to_string(prefix->length), length);
        } else {
            ASSERT_FALSE(prefix.has_value());
            EXPECT_EQ(std::string(tinyrpc::to_string(prefix.error())), item.expectation);
        }
        return;
    }

    if (item.operation == "grpc_prefix_peek") {
        std::vector<std::uint8_t> input;
        std::string error;
        ASSERT_TRUE(parse_bytes(item.input, input, error)) << error;
        const auto length = peek_grpc_length(BufferView(input.data(), input.size()));
        if (length.has_value()) {
            EXPECT_EQ(std::to_string(length.value()), item.expectation);
        } else {
            EXPECT_EQ(std::string(tinyrpc::to_string(length.error())), item.expectation);
        }
        return;
    }

    if (item.operation == "grpc_status_name") {
        std::uint64_t raw = 0;
        ASSERT_TRUE(parse_u64(item.input, raw));
        ASSERT_LE(raw, 0xFFFFFFFFULL);
        const std::string_view name = grpc_status_name(static_cast<GrpcStatus>(raw));
        EXPECT_EQ(std::string(name), item.expectation);
        return;
    }

    if (item.operation == "grpc_status_from_error") {
        ErrorCode code = ErrorCode::OK;
        ASSERT_TRUE(error_code_from_name(item.input, code)) << item.input;
        const std::string_view name = grpc_status_name(grpc_status_from_error(code));
        EXPECT_EQ(std::string(name), item.expectation);
        return;
    }

    if (item.operation == "grpc_trailers") {
        Fields fields;
        std::string error;
        ASSERT_TRUE(parse_fields(item.input, fields, error)) << error;
        std::uint64_t raw_status = 0;
        ASSERT_TRUE(require_u64_field(fields, "status", raw_status));
        ASSERT_LE(raw_status, 0xFFFFFFFFULL);
        std::string raw_message;
        find_field(fields, "message", raw_message);
        std::string message = raw_message;
        if (raw_message.rfind("text:", 0) == 0 || raw_message.rfind("hex:", 0) == 0) {
            std::vector<std::uint8_t> bytes;
            ASSERT_TRUE(parse_bytes(raw_message, bytes, error)) << error;
            message.assign(bytes.begin(), bytes.end());
        }
        const auto trailers = grpc_trailers(static_cast<GrpcStatus>(raw_status), message);
        std::string actual;
        for (const auto& header : trailers) {
            if (!actual.empty()) {
                actual += ';';
            }
            actual += header.first + "=" + header.second;
        }
        EXPECT_EQ(actual, item.expectation);
        return;
    }

    ADD_FAILURE() << "unknown gRPC operation: " << item.operation;
}

std::string serialize_http_request(const tinyrpc::http::HttpRequest& request) {
    std::string output = "ok;method=";
    switch (request.method) {
        case tinyrpc::http::HttpMethod::GET:
            output += "GET";
            break;
        case tinyrpc::http::HttpMethod::POST:
            output += "POST";
            break;
    }
    output += ";target=" + request.target;
    output += ";minor=" + std::to_string(request.minor_version);
    output += ";keep_alive=" + std::string(request.keep_alive() ? "1" : "0");
    output += ";body=hex:" + to_hex(std::string_view(request.body));
    output += ";consumed=" + std::to_string(request.encoded_size);
    for (const auto& header : request.headers) {
        output += ";header=" + header.first + ":" + header.second;
    }
    return output;
}

void run_http_case(const FixtureCase& item) {
    if (item.operation != "http_request_parse") {
        ADD_FAILURE() << "unknown HTTP operation: " << item.operation;
        return;
    }
    std::vector<std::uint8_t> input;
    std::string error;
    ASSERT_TRUE(parse_bytes(item.input, input, error)) << error;
    const auto request = tinyrpc::http::parse_http_request(BufferView(input.data(), input.size()));
    if (item.expectation.rfind("ok;", 0) == 0) {
        ASSERT_TRUE(request.has_value()) << tinyrpc::to_string(request.error());
        EXPECT_EQ(serialize_http_request(request.value()), item.expectation);
    } else {
        ASSERT_FALSE(request.has_value());
        EXPECT_EQ(std::string(tinyrpc::to_string(request.error())), item.expectation);
    }
}

template <typename Runner>
void run_fixture_file(const char* filename, Runner runner) {
    std::vector<FixtureCase> cases;
    std::string error;
    ASSERT_TRUE(load_fixture(filename, cases, error)) << error;
    ASSERT_FALSE(cases.empty());
    for (const FixtureCase& item : cases) {
        SCOPED_TRACE(std::string(filename) + ":" + std::to_string(item.line) + " " + item.name);
        runner(item);
    }
}

TEST(ConformanceFixtureTest, NativeV1Fixtures) {
    run_fixture_file("native_v1.txt", run_native_case);
}

TEST(ConformanceFixtureTest, GrpcFramingFixtures) {
    run_fixture_file("grpc_framing.txt", run_grpc_case);
}

TEST(ConformanceFixtureTest, Http1BaselineFixtures) {
    run_fixture_file("http1_baseline.txt", run_http_case);
}

}  // namespace conformance_fixture_test
