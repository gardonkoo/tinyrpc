#include <cstddef>
#include <cstdint>

#include "tinyrpc/http/http_message.hpp"
#include "tinyrpc/util/buffer_view.hpp"

// Fuzz entry point for the HTTP/1.0 request parser used by the admin server.
// A successful parse is also round-tripped through the response serializer so
// the header writer sees hostile but accepted values.
extern "C" int tinyrpc_fuzz_one_input(const std::uint8_t* data, std::size_t size) {
    const tinyrpc::BufferView input(data, size);
    const auto request = tinyrpc::http::parse_http_request(input);
    if (!request) {
        return 0;
    }

    tinyrpc::http::HttpResponse response;
    response.body = request.value().path;
    (void)response.serialize(request.value().minor_version, request.value().keep_alive());
    return 0;
}
