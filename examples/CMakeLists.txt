#The samples are documentation that compiles: the TLS ones read the ini file beside them and
#serve or ask for one request, so a key that stops being read fails here instead of in a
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

#The record layer lives in its own archive -- `make_context` and `available_providers` are
#there, behind the registry that keeps provider headers out of the public include tree -- so a
#program that assembles a `[tls]` section links the component .The configure check above is
#what makes this a bare link rather than a `TARGET` guard.
function(tinyrpc_add_example name)
    add_executable(${name} ${ARGN})
    tinyrpc_apply_build_options(${name})
    #The default path of the sample file, the same way the tests reach their fixtures: a run
    #out of a build directory then needs no copy step.
    target_compile_definitions(${name} PRIVATE TINYRPC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    target_link_libraries(${name} PRIVATE Threads::Threads tinyrpc::tls)
endfunction()

tinyrpc_add_example(tinyrpc_example_tls_server tls_server.cpp)
tinyrpc_add_example(tinyrpc_example_tls_client tls_client.cpp)
#The handler contract, with no ini and no socket: the two reply shapes of one echo, and what each
#does with its buffer. It links what every sample links because a build with examples on already
#has TLS on; nothing here reads a `[tls]` section.
tinyrpc_add_example(tinyrpc_example_in_place_echo in_place_echo.cpp)
