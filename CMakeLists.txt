cmake_minimum_required(VERSION 4.5)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are not supported. Use a preset: cmake --preset debug")
endif()

# Must precede project() so the C++ compiler is detected with std-module support.
include(cmake/import-std-gate.cmake)

project(centurion_engine
  VERSION 0.1.0
  DESCRIPTION "Durable, deterministic Lua workflow engine"
  # C is required by the vendored C dependencies (SQLite and Lua, from P2 on).
  LANGUAGES C CXX)

# A consumer that builds the engine as a subproject brings its own toolchain;
# it still has to satisfy the C++26 `import std` check below.
if(PROJECT_IS_TOP_LEVEL AND
   (NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS CENTURION_ENGINE_LLVM_MIN_MAJOR))
  message(FATAL_ERROR
    "centurion-engine requires LLVM clang ${CENTURION_ENGINE_LLVM_MIN_MAJOR}+ selected by cmake/llvm-toolchain.cmake; "
    "got ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}. Configure through a preset.")
endif()

# CMake 4.5 made `import std` stable for every C++20+ standard and reports a
# toolchain that cannot provide it through this message (it no longer sets
# CMAKE_CXX_COMPILER_IMPORT_STD).
if(CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE)
  message(FATAL_ERROR "${CMAKE_CXX_COMPILER} cannot provide `import std`: ${CMAKE_CXX_COMPILER_IMPORT_STD_ERROR_MESSAGE}")
endif()

include(CTest)
include(GNUInstallDirs)
include(cmake/dependencies.cmake)
include(cmake/architecture.cmake)
include(cmake/targets.cmake)
include(cmake/third-party-licenses.cmake)
if(PROJECT_IS_TOP_LEVEL)
  include(cmake/lint.cmake)
endif()

add_subdirectory(src)

# The release ships the vendored packages' notices with centurion-workflow:
# cmake --install <build> --component third-party-licenses.
option(CENTURION_ENGINE_INSTALL_LICENSES
  "Install the vendored packages' licence notices (component third-party-licenses)" ${PROJECT_IS_TOP_LEVEL})
if(CENTURION_ENGINE_INSTALL_LICENSES)
  centurion_engine_install_third_party_licenses(third-party-licenses)
endif()

centurion_engine_check_architecture()
centurion_engine_write_test_manifest()
