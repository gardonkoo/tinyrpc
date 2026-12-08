# IDL compiler: turns .idl sources into typed C++ headers.
add_executable(idlc main.cpp)
tinyrpc_apply_build_options(idlc)

install(TARGETS idlc RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
