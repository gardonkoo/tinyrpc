// The single definition site for the RPC channel bodies.
//
// The implementation lives in the detail header so that the header-only build can
// include the very same text: this unit is what the compiled library compiles once.
#include "tinyrpc/detail/rpc_channel_impl.hpp"  // IWYU pragma: keep