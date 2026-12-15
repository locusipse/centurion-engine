# A throwaway project that consumes the INSTALLED etcli package.
#
# Deliberately standalone: it is configured by scripts/test-consumer.cmake as
# its own CMake project against an install prefix, knowing nothing about
# etcli's source tree. That is the entire point — everything else in this
# repository consumes etcli as an in-tree target, so nothing else would
# notice if the install rules, the export set, or the module FILE_SET
# regressed.

cmake_minimum_required(VERSION 4.5)

project(etcli_consumer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES ON)

find_package(etcli REQUIRED)

add_executable(etcli_consumer main.cpp)
set_target_properties(etcli_consumer PROPERTIES CXX_STANDARD 26 CXX_MODULE_STD ON)
target_link_libraries(etcli_consumer PRIVATE etcli::etcli etcli::run etcli::generate)
