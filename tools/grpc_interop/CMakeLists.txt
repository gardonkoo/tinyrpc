# The gRPC interop fixture: an endpoint real clients call, and the Go client that calls it.
#
# Why a switch of its own rather than part of TINYRPC_BUILD_EXAMPLES: the samples read the shipped
# ini files and need TLS, while this program serves plaintext gRPC and exists only to be driven by
# `scripts/grpc_interop.sh`. A consumer of the installed package wants neither, and a default build
# should not pay for a fixture. Neither Go program is built here -- they need a Go toolchain, which
# CMake is not the right place to require -- so this directory carries their sources and the
# script builds them.
#
# Nothing here is installed or exported: the fixture is a test corpus that happens to be a program.

if(NOT TINYRPC_ENABLE_COMPRESSION)
    # Not a hard requirement of the fixture, but the harness runs compression legs through this
    # endpoint in the same job, and a build without the component would answer `UNIMPLEMENTED`
    # for `grpc-encoding: gzip` -- a support matrix that says "not built here" is one nobody can
    # read as a compatibility claim.
    message(FATAL_ERROR
        "TINYRPC_BUILD_INTEROP=ON needs TINYRPC_ENABLE_COMPRESSION=ON: the harness exercises "
        "gzip on the wire, and a build without the component can only refuse it.")
endif()

if(NOT TINYRPC_ENABLE_TLS)
    # Same argument, one layer down: the harness has legs that hand the fixture a certificate and
    # dial it with `grpcurl -cacert`. `tls::make_assembly` needs a provider symbol a plaintext
    # build does not carry, so the fixture would not even link -- refusing at configure time names
    # the switch instead of a link error nobody asked for.
    message(FATAL_ERROR
        "TINYRPC_BUILD_INTEROP=ON needs TINYRPC_ENABLE_TLS=ON: the harness runs the same legs "
        "over TLS with ALPN h2, and this build carries no provider to serve them with.")
endif()

find_package(Threads REQUIRED)

add_executable(tinyrpc_interop_server server.cpp)
tinyrpc_apply_build_options(tinyrpc_interop_server)
# The compression component is linked in as well as required above: `grpc-encoding: gzip` on the
# wire is exercised through this endpoint, and the compressor lives in that archive. `tinyrpc::tls`
# is the second one, for the same kind of reason: `make_assembly` -- what turns two PEM files into
# the record layer `Options::tls` takes -- calls `make_context` and `available_providers`, which
# only that archive compiles.
target_link_libraries(tinyrpc_interop_server PRIVATE Threads::Threads tinyrpc::tinyrpc
                                                      tinyrpc_compress tinyrpc::tls)

# The other direction, so the harness has both: this program is tinyrpc as the caller and grpc-go
# as the answer, which is the only way a mistake in what this library writes gets caught by
# something that does not share its decoder. It links the compressor for the same reason: it sends
# its requests gzip-encoded, so a framed message whose flag and `grpc-encoding` disagree is refused
# by grpc-go instead of by our own decoder. It needs no TLS provider -- these legs are plaintext.
add_executable(tinyrpc_interop_facade_client facade_client.cpp)
tinyrpc_apply_build_options(tinyrpc_interop_facade_client)
target_link_libraries(tinyrpc_interop_facade_client PRIVATE Threads::Threads tinyrpc::tinyrpc
                                                           tinyrpc_compress)
