#ifndef TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP
#define TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP

#include <cerrno>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "test_socket_compat.hpp"
#include "tinyrpc/net/io_status.hpp"
#include "tinyrpc/net/transport.hpp"
#include "tinyrpc/util/buffer_view.hpp"

namespace tinyrpc::test {

// Transport whose every call is scripted by the test. It is the seam the
// connection uses for its syscalls, so a test can hand it a partial read, a
// would-block write or a fatal errno without going through a real socket.
class ScriptedTransport final : public tinyrpc::Transport {
public:
    using ReadHandler = std::function<std::ptrdiff_t(tinyrpc::MutableBufferView)>;
    using WriteHandler = std::function<std::ptrdiff_t(tinyrpc::BufferView)>;
    using ScatterWriteHandler =
        std::function<std::ptrdiff_t(const tinyrpc::BufferView* parts, std::size_t count)>;

    tinyrpc::NativeSocket fd() const noexcept override { return fd_; }

    std::ptrdiff_t read(tinyrpc::MutableBufferView destination) override {
        return read_handler_ == nullptr ? -1 : read_handler_(destination);
    }

    std::ptrdiff_t write(tinyrpc::BufferView source) override {
        return write_handler_ == nullptr ? -1 : write_handler_(source);
    }

    std::ptrdiff_t write_scatter(const tinyrpc::BufferView* parts, std::size_t count) override {
        ++write_scatter_calls_;
        if (scatter_write_handler_ != nullptr) {
            return scatter_write_handler_(parts, count);
        }
        std::ptrdiff_t total = 0;
        for (std::size_t index = 0; index < count; ++index) {
            total += static_cast<std::ptrdiff_t>(parts[index].size());
        }
        return total;
    }

    std::size_t pending_output() const noexcept override { return pending_output_; }

    // Empty unless the test says otherwise, which is what makes this transport behave like a
    // plain socket by default.
    std::optional<tinyrpc::IoStatus> last_status() const noexcept override { return last_status_; }

    std::string_view negotiated_protocol() const noexcept override { return protocol_; }

    bool plaintext_ready() const noexcept override { return plaintext_ready_; }

    void set_fd(tinyrpc::NativeSocket fd) noexcept { fd_ = fd; }
    void set_read(ReadHandler handler) { read_handler_ = std::move(handler); }
    void set_write(WriteHandler handler) { write_handler_ = std::move(handler); }
    void set_write_scatter(ScatterWriteHandler handler) {
        scatter_write_handler_ = std::move(handler);
    }
    void set_pending_output(std::size_t pending) noexcept { pending_output_ = pending; }
    void set_last_status(std::optional<tinyrpc::IoStatus> status) noexcept {
        last_status_ = status;
    }
    void set_negotiated_protocol(std::string_view protocol) { protocol_ = std::string(protocol); }
    void set_plaintext_ready(bool ready) noexcept { plaintext_ready_ = ready; }
    void set_errno(int value) noexcept { tinyrpc::test::set_socket_error(value); }
    std::size_t write_scatter_calls() const noexcept { return write_scatter_calls_; }

private:
    tinyrpc::NativeSocket fd_ = tinyrpc::INVALID_NATIVE_SOCKET;
    std::size_t pending_output_ = 0;
    std::size_t write_scatter_calls_ = 0;
    std::optional<tinyrpc::IoStatus> last_status_;
    std::string protocol_;
    bool plaintext_ready_ = true;
    ReadHandler read_handler_;
    WriteHandler write_handler_;
    ScatterWriteHandler scatter_write_handler_;
};

}  // namespace tinyrpc::test

#endif  // TINYRPC_TESTS_SCRIPTED_TRANSPORT_HPP
