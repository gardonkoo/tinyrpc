#ifndef TINYRPC_RPC_EDGE_ADMISSION_HPP
#define TINYRPC_RPC_EDGE_ADMISSION_HPP

#include <cstdint>
#include <utility>

#include "tinyrpc/governance/edge_policy.hpp"
#include "tinyrpc/net/admission.hpp"

namespace tinyrpc::rpc {

// The edge policy answers for a connection it admitted; a connection asks in bytes. This holds
// the handle and translates between the two, so the accept path can hand a socket its charge
// before either side knows about the other.
//
// One object per accepted socket, owned by that connection and released by its destructor: the
// quota goes back on every path a connection ends, including the ones that never finish a
// handshake. Without a policy there is no handle and the server installs no accounting at all,
// which is why an empty policy costs the read path not even a branch on a null policy object.
class EdgeAdmission final : public net::AdmissionAccounting {
public:
    explicit EdgeAdmission(governance::EdgeConnection connection) noexcept
        : connection_(std::move(connection)) {}

    bool admit_request() override { return connection_.admit_request(governance::edge_now_ms()); }

    bool note_read(std::uint64_t bytes) override {
        // The policy answers "violated" for a caller that reads it the way the HTTP paths do;
        // a connection asks the opposite question, so the answer is inverted here rather than
        // written twice.
        return !connection_.observe_read(bytes, governance::edge_now_ms());
    }

    void restart_read_window() override {
        connection_.restart_read_window(governance::edge_now_ms());
    }

private:
    governance::EdgeConnection connection_;
};

}  // namespace tinyrpc::rpc

#endif  // TINYRPC_RPC_EDGE_ADMISSION_HPP
