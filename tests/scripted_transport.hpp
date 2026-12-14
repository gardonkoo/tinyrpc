#ifndef TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP
#define TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP

#include <cstddef>

#include <gmock/gmock.h>

#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::test {

// Transport whose every call is scripted by the test. It is the seam the
// connection uses for its syscalls, so a test can hand it a partial read, a
// would-block write or a fatal errno without going through a real socket.
class ScriptedTransport final : public tinyrpc::Transport {
public:
    ScriptedTransport() = default;

    MOCK_METHOD(int, fd, (), (const, noexcept, override));
    MOCK_METHOD(std::ptrdiff_t, read, (tinyrpc::MutableBufferView), (override));
    MOCK_METHOD(std::ptrdiff_t, write, (tinyrpc::BufferView), (override));
    MOCK_METHOD(std::ptrdiff_t, write_scatter,
                (const tinyrpc::BufferView* parts, std::size_t count), (override));
    MOCK_METHOD(std::size_t, pending_output, (), (const, noexcept, override));
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP
