#ifndef TINYRPC_NET_ADMISSION_HPP
#define TINYRPC_NET_ADMISSION_HPP

#include <cstdint>

namespace tinyrpc::net {

// What an accept path charged for a socket, in the only three terms the connection itself asks
// about it: may this socket start one more request, did what it just sent keep it worth serving,
// and is it between transfers.
//
// A seam rather than a direct dependency, for the reason docs/design.md 1.1 gives: the verdict is
// a governance decision, and Net depends on Base, Codec, Timer and Log. Transport is a seam here
// for the same reason, and no connection knows whether it carries TLS.
//
// The clock belongs to the implementation. Every question is asked in the caller's terms, and
// the caller is not the one that knows when the window began or what a fair rate is.
//
// An object of this shape lives as long as the connection: the accept path builds it, the
// connection keeps it, and destroying the connection gives the charge back. There is deliberately
// no release method -- a second way to give it back is a second way to forget to.
class AdmissionAccounting {
public:
    AdmissionAccounting() = default;
    AdmissionAccounting(const AdmissionAccounting&) = delete;
    AdmissionAccounting& operator=(const AdmissionAccounting&) = delete;
    virtual ~AdmissionAccounting() = default;

    // False when this socket has spent the requests it may start right now. The caller answers
    // that frame and keeps the connection, so the peer learns why instead of seeing a socket
    // dropped mid-conversation.
    virtual bool admit_request() = 0;

    // The bytes one read event brought. False when the connection has fallen far enough behind
    // its read budget to be dropped: a peer that trickles a frame it announced is holding a
    // slot in the pipeline for as long as it likes, which is the slow-read analogue of a flood.
    virtual bool note_read(std::uint64_t bytes) = 0;

    // The peer is between transfers: nothing is buffered and nothing is outstanding, so the
    // bytes about to arrive belong to a request nobody is being charged for yet. Called only on
    // that boundary, because restarting mid-transfer would let a peer reset its own budget.
    virtual void restart_read_window() = 0;
};

}  // namespace tinyrpc::net

#endif  // TINYRPC_NET_ADMISSION_HPP
