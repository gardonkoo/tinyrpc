cmake_minimum_required(VERSION 3.20)
project(tinyrpc_component_consumer LANGUAGES CXX)

# Both optional components, requested by name. This file is the check: an installed package
# that exports the archives but not the component names fails here with "tinyrpc does not
# provide tls", which is the difference between shipping files and shipping a package.
find_package(tinyrpc 0.1 REQUIRED COMPONENTS tls compression)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc tinyrpc::compress tinyrpc::tls)