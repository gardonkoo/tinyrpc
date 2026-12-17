#include <tinyrpc/tinyrpc.hpp>  // IWYU pragma: keep

// A consumer that sees only the installed umbrella header. It calls a representative
// symbol from each major module so an accidentally omitted include or an unlinked core
// definition fails here, in both the compiled and header-only delivery modes.
int main() {
    using namespace tinyrpc;
    bool ok = VERSION_MAJOR >= 0 && VERSION_MINOR >= 0 && VERSION_PATCH >= 0;

    codec::FrameHeader header;
    header.type = codec::MessageType::UNARY_REQUEST;
    header.request_id = 1;
    Buffer encoded;
    const auto encode_result = codec::encode_frame(
        header, BufferView("Echo", 4), BufferView("call", 4), BufferView("hi", 2), encoded);
    ok = ok && encode_result.has_value();
    if (encode_result.has_value()) {
        const auto decoded = codec::decode_frame(encoded.view());
        ok = ok && decoded.has_value() && decoded->service_name.as_string_view() == "Echo" &&
             decoded->method_name.as_string_view() == "call" &&
             decoded->payload.as_string_view() == "hi";
    }

    const std::string_view request_text = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
    const auto request =
        http::parse_http_request(BufferView(request_text.data(), request_text.size()));
    ok = ok && request.has_value() && request->method == http::HttpMethod::GET &&
         request->path == "/health" && request->keep_alive();

    const std::string grpc_wire = http2::encode_grpc_message(BufferView("ping", 4));
    const auto prefix = http2::parse_grpc_prefix(
        BufferView(reinterpret_cast<const std::uint8_t*>(grpc_wire.data()), grpc_wire.size()));
    ok = ok && prefix.has_value() && !prefix->compressed && prefix->length == 4;
    ok = ok && http2::grpc_status_name(http2::grpc_status_from_error(ErrorCode::NOT_FOUND)) ==
                   "NOT_FOUND";
    const auto trailers = http2::grpc_trailers(http2::GrpcStatus::Unimplemented, "unsupported");
    ok = ok && trailers.size() == 2 && trailers[0].first == "grpc-status" &&
         trailers[0].second == "12" && trailers[1].first == "grpc-message";

    const auto json = config::JsonParser::parse("42");
    ok = ok && json.has_value();
    if (json.has_value()) {
        const auto number = json.value().as_int();
        ok = ok && number.has_value() && number.value() == 42;
    }
    const auto ini = config::IniDocument::parse("[server]\nport=8080\n");
    ok = ok && ini.has_value() && ini.value().section_count() == 1;
    if (ini.has_value()) {
        const auto value = ini.value().get("server", "port");
        ok = ok && value.has_value() && value.value() == "8080";
    }

    idl::Schema schema;
    const auto parsed = idl::parse_idl("message Ping { optional int32 id = 1; }", schema);
    ok = ok && parsed.has_value() && schema.message_count() == 1;
    ok = ok && !idl::resolve_import_path("service/main.idl", "common.idl").empty();

    const std::string_view channel_host = "127.0.0.1";
    const rpc::RpcChannel channel(std::string(channel_host), 1);
    ok = ok && channel.host() == channel_host && channel.port() == 1;
    const rpc::RpcClient client;
    ok = ok && client.node_count() == 0;
    const auto server_stop = &rpc::RpcServer::stop;
    const auto server_service_count = &rpc::RpcServer::service_count;
    (void)server_stop;
    (void)server_service_count;

    return ok ? 0 : 1;
}
