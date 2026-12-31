#ifndef TINYRPC_NET_TLS_ABI_ADAPTER_HPP
#define TINYRPC_NET_TLS_ABI_ADAPTER_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/socket_handle.hpp"
#include "tinyrpc/net/tls/internal/provider_abi.h"
#include "tinyrpc/net/tls/tls.hpp"
#include "tinyrpc/util/buffer_view.hpp"
#include "tinyrpc/util/fd_guard.hpp"

namespace tinyrpc::tls::internal {

// Adapts one loaded provider to the C++ seam.
//
// The point of the indirection: everything above this header — the connection, the server,
// the channel, the interceptor chain — is written against `Session` and `Context`, so it
// never sees a provider ABI, let alone a backend's own types. Swapping OpenSSL for mbedTLS
// is a different descriptor in the registry, not a different compile.
class AbiSession final : public Session {
public:
    AbiSession(const tinyrpc_tls_provider_v1* provider, void* handle, NativeSocket fd)
        : provider_(provider), handle_(handle), fd_(fd) {}

    ~AbiSession() override {
        if (handle_ != nullptr) {
            provider_->session_free(handle_);
        }
    }

    AbiSession(const AbiSession&) = delete;
    AbiSession& operator=(const AbiSession&) = delete;

    NativeSocket fd() const noexcept override { return fd_; }

    HandshakeStatus handshake() override {
        switch (provider_->handshake(handle_)) {
            case TINYRPC_TLS_HANDSHAKE_DONE:
                return HandshakeStatus::Done;
            case TINYRPC_TLS_HANDSHAKE_IN_PROGRESS:
                return HandshakeStatus::InProgress;
            default:
                return HandshakeStatus::Failed;
        }
    }

    std::ptrdiff_t read(MutableBufferView destination) override {
        return static_cast<std::ptrdiff_t>(
            provider_->read(handle_, destination.data(), destination.size()));
    }

    std::ptrdiff_t write(BufferView source) override {
        return static_cast<std::ptrdiff_t>(provider_->write(handle_, source.data(), source.size()));
    }

    std::ptrdiff_t flush_pending() override {
        return static_cast<std::ptrdiff_t>(provider_->flush_pending(handle_));
    }

    std::size_t pending_output() const override { return provider_->pending_output(handle_); }

    std::string peer_identity() const override {
        char buffer[RPC_TLS_MAX_PEER_IDENTITY + 1] = {0};
        const std::size_t written = provider_->peer_identity(handle_, buffer, sizeof(buffer));
        return std::string(buffer, written);
    }

    std::string negotiated_alpn() const override {
        if (provider_->negotiated_alpn == nullptr) {
            return {};
        }
        char buffer[RPC_TLS_MAX_PROTOCOL_NAME + 1] = {0};
        const std::size_t written = provider_->negotiated_alpn(handle_, buffer, sizeof(buffer));
        return std::string(buffer, written);
    }

    void shutdown() noexcept override {
        if (handle_ != nullptr) {
            provider_->shutdown(handle_);
        }
    }

    std::string export_session() override {
        if (provider_->session_export == nullptr) {
            return {};
        }
        const std::size_t needed = provider_->session_export(handle_, nullptr, 0);
        if (needed == 0) {
            return {};
        }
        if (needed > RPC_TLS_MAX_SESSION_MATERIAL) {
            // Dropped rather than truncated: half a session is not a session, and the bound
            // exists so a peer cannot make this layer hold an arbitrary number of bytes.
            TINYRPC_LOG_WARN("tls: session material is %zu bytes, above the %zu byte bound", needed,
                             RPC_TLS_MAX_SESSION_MATERIAL);
            return {};
        }
        std::string material(needed, '\0');
        const std::size_t written = provider_->session_export(
            handle_, reinterpret_cast<unsigned char*>(material.data()), material.size());
        if (written != needed) {
            return {};
        }
        return material;
    }

    bool offer_session(std::string_view material) override {
        if (provider_->session_import == nullptr || material.empty()) {
            return false;
        }
        return provider_->session_import(handle_,
                                         reinterpret_cast<const unsigned char*>(material.data()),
                                         material.size()) != 0;
    }

    bool resumed() const noexcept override {
        if (provider_->session_reused == nullptr) {
            return false;
        }
        return provider_->session_reused(handle_) != 0;
    }

private:
    const tinyrpc_tls_provider_v1* provider_;
    void* handle_;
    NativeSocket fd_;
};

class AbiContext final : public Context {
public:
    AbiContext(const tinyrpc_tls_provider_v1* provider, void* handle)
        : provider_(provider), handle_(handle) {
        const tinyrpc_tls_caps_v1& caps = provider->caps;
        capabilities_.tls12 = caps.tls12 != 0;
        capabilities_.tls13 = caps.tls13 != 0;
        capabilities_.client_certificate = caps.client_certificate != 0;
        capabilities_.alpn = caps.alpn != 0;
        capabilities_.sni = caps.sni != 0;
        capabilities_.session_reuse = caps.session_reuse != 0;
        capabilities_.session_ticket_key = caps.session_ticket_key != 0;
    }

    ~AbiContext() override {
        if (handle_ != nullptr) {
            provider_->context_free(handle_);
        }
    }

    std::unique_ptr<Session> create(FdGuard socket) override {
        char error[256] = {0};
        // Remembered before the descriptor is handed over: the ABI keeps it inside the
        // session, and `Transport::fd()` has to answer without a call into the backend.
        const NativeSocket fd = socket.get();
        void* session = provider_->session_new(
            handle_, static_cast<std::uintptr_t>(socket.release()), error, sizeof(error));
        if (session == nullptr) {
            return nullptr;
        }
        return std::make_unique<AbiSession>(provider_, session, fd);
    }

    const Capabilities& capabilities() const noexcept override { return capabilities_; }

    std::string_view provider() const noexcept override { return provider_->name; }

private:
    const tinyrpc_tls_provider_v1* provider_;
    void* handle_;
    Capabilities capabilities_;
};

// Wraps a resolved ABI configuration into the seam. Returns null when the provider refused
// the configuration; the reason is logged by the provider itself.
inline std::shared_ptr<Context> adapt_context(const tinyrpc_tls_provider_v1* provider,
                                              const tinyrpc_tls_config_v1& config) {
    char error[256] = {0};
    void* handle = provider->context_new(&config, error, sizeof(error));
    if (handle == nullptr) {
        return nullptr;
    }
    return std::make_shared<AbiContext>(provider, handle);
}

}  // namespace tinyrpc::tls::internal

#endif  // TINYRPC_NET_TLS_ABI_ADAPTER_HPP
