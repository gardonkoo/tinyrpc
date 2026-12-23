#ifndef TINYRPC_NET_ACCEPTOR_HPP
#define TINYRPC_NET_ACCEPTOR_HPP

#include <cstdint>
#include <functional>
#include <utility>

#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"
#include "tinyrpc/log/logger.hpp"
#include "tinyrpc/net/internal/reactor_io_driver.hpp"
#include "tinyrpc/net/io_driver.hpp"
#include "tinyrpc/net/listener.hpp"
#include "tinyrpc/net/reactor.hpp"

namespace tinyrpc {

// The one accept handler.
//
// Four copies of "hold the listening descriptor, call this callback when it is readable,
// unregister on error" lived beside the four servers, differing only in whether they kept a
// driver pointer. This is that copy: the callback returns false to stop listening, and the
// registration is undone in exactly one place, so a failed add, an error report and a stop all
// unregister once.
//
// It deliberately does not accept() by itself. The driver owns that step: a readiness backend
// runs accept() when the callback asks for it, and a completion backend hands over a socket
// whose AcceptEx already finished. That is also why the accepted socket's family is the
// driver's business: it asks the listener (socket_family) rather than assuming IPv4.
class Acceptor : public EventHandler {
public:
    Acceptor(IoDriver& driver, Listener listener, std::function<bool()> on_accept)
        : holder_(driver),
          driver_(holder_.get()),
          listener_(std::move(listener)),
          on_accept_(std::move(on_accept)) {}

    Acceptor(Reactor& reactor, Listener listener, std::function<bool()> on_accept)
        : holder_(reactor),
          driver_(holder_.get()),
          listener_(std::move(listener)),
          on_accept_(std::move(on_accept)) {}

    ~Acceptor() override { close(); }

    Acceptor(const Acceptor&) = delete;
    Acceptor& operator=(const Acceptor&) = delete;

    // Registers the listener as readable. Until this succeeds nothing is registered, so a
    // server that gives up on the listener has nothing to undo.
    Expected<void> start() {
        if (registered_) {
            return make_ok();
        }
        const Expected<void> added =
            driver_.add(listener_.fd(), this, EventMask::READABLE | EventMask::EDGE);
        if (!added.has_value()) {
            return added.error();
        }
        registered_ = true;
        return make_ok();
    }

    // Unregisters once. Safe from the destructor and from an error report, which is what keeps
    // a listener whose backend already dropped it from being removed twice.
    void close() noexcept {
        if (!registered_) {
            return;
        }
        registered_ = false;
        (void)driver_.remove(listener_.fd());
    }

    bool handle_read() override { return on_accept_ ? on_accept_() : false; }

    bool handle_write() override { return true; }

    void handle_error() override {
        TINYRPC_LOG_ERROR("listener reported an io error; stopping the accept loop");
        close();
    }

    NativeSocket fd() const override { return listener_.fd(); }

    IoDriver& io_driver() noexcept { return driver_; }

    // The socket and the address it answers on, for a server that has to log or report it.
    const Listener& listener() const noexcept { return listener_; }

    std::uint16_t port() const noexcept { return listener_.port(); }

    int family() const noexcept { return listener_.family(); }

private:
    ::tinyrpc::net::internal::IoDriverHolder holder_;
    IoDriver& driver_;
    Listener listener_;
    std::function<bool()> on_accept_;
    bool registered_ = false;
};

}  // namespace tinyrpc

#endif  // TINYRPC_NET_ACCEPTOR_HPP
