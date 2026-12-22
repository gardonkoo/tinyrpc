#The samples are documentation that compiles: each one reads the ini file beside it and
#serves or asks for one request, so a key that stops being read fails here instead of in a
#reader's deployment .Nothing here is installed or exported.

#Refused here rather than left to the linker: `make_assembly` -- what turns the ini file into
#a record layer, and the reason these programs exist -- calls `make_context` and
#`available_providers`, which only the `tinyrpc_tls` archive compiles. A build with TLS off
#would therefore fail with two undefined references from a header, which names neither of the
#two switches that have to agree .The message names both.
if(NOT TINYRPC_ENABLE_TLS)
    message(FATAL_ERROR
        "TINYRPC_BUILD_EXAMPLES=ON needs TINYRPC_ENABLE_TLS=ON: the samples assemble a [tls] "
        "section, and the symbols that do it live in the tinyrpc_tls archive, which only a "
        "TLS-enabled build creates. Enable TLS or turn TINYRPC_BUILD_EXAMPLES off.")
endif()

find_package(Threads REQUIRED)

add_executable(tinyrpc_example_tls_server tls_server.cpp)

tinyrpc_apply_build_options(tinyrpc_example_tls_server)
#The default path of the sample file, the same way the tests reach their fixtures: a run out
#of a build directory then needs no copy step.
target_compile_definitions(tinyrpc_example_tls_server
    PRIVATE TINYRPC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(tinyrpc_example_tls_server PRIVATE Threads::Threads)

#The record layer lives in its own archive -- `make_context` and `available_providers` are
#there, behind the registry that keeps provider headers out of the public include tree -- so a
#program that assembles a `[tls]` section links the component. The configure check above is
#what makes this a bare link rather than a `TARGET` guard.
target_link_libraries(tinyrpc_example_tls_server PRIVATE tinyrpc::tls)
