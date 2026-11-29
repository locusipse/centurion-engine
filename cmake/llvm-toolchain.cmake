# Selects one coherent LLVM installation: clang, libc++ (headers, library and
# module metadata), clang-format and clang-tidy all come from the same prefix.
#
# Resolution order for the installation root:
#   1. -DCENTURION_ENGINE_LLVM_ROOT=<prefix>
#   2. the LLVM_ROOT environment variable
#   3. `brew --prefix llvm` when Homebrew is present
#   4. the directory containing clang++ on PATH
# Configure fails rather than falling back to a different compiler.

set(CENTURION_ENGINE_LLVM_MIN_MAJOR 23)

# The toolchain file is re-read for every try_compile project; forward the
# selected root so those projects resolve the same installation.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CENTURION_ENGINE_LLVM_ROOT)

include("${CMAKE_CURRENT_LIST_DIR}/llvm-root.cmake")

set(_ce_clangxx "${CENTURION_ENGINE_LLVM_ROOT}/bin/clang++")
set(_ce_clang "${CENTURION_ENGINE_LLVM_ROOT}/bin/clang")
if(NOT EXISTS "${_ce_clangxx}")
  message(FATAL_ERROR "No clang++ under CENTURION_ENGINE_LLVM_ROOT='${CENTURION_ENGINE_LLVM_ROOT}'. Set -DCENTURION_ENGINE_LLVM_ROOT to an LLVM ${CENTURION_ENGINE_LLVM_MIN_MAJOR}+ installation.")
endif()

set(CMAKE_C_COMPILER "${_ce_clang}")
set(CMAKE_CXX_COMPILER "${_ce_clangxx}")

# libc++ module metadata. Homebrew places it in lib/c++/, which clang's default
# search does not cover, so ask the compiler for both known layouts.
foreach(_ce_candidate IN ITEMS "c++/libc++.modules.json" "libc++.modules.json")
  execute_process(
    COMMAND "${_ce_clangxx}" -stdlib=libc++ "-print-file-name=${_ce_candidate}"
    OUTPUT_VARIABLE _ce_modules_json
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(IS_ABSOLUTE "${_ce_modules_json}" AND EXISTS "${_ce_modules_json}")
    break()
  endif()
  unset(_ce_modules_json)
endforeach()
if(NOT _ce_modules_json)
  message(FATAL_ERROR "Cannot locate libc++.modules.json for ${_ce_clangxx}; `import std;` needs libc++ built with module support.")
endif()
file(REAL_PATH "${_ce_modules_json}" _ce_modules_json)
set(CMAKE_CXX_STDLIB_MODULES_JSON "${_ce_modules_json}")

# Link and run against the libc++ that matches the headers and std module,
# not whatever libc++ the platform ships (/usr/lib on macOS).
cmake_path(GET _ce_modules_json PARENT_PATH _ce_libcxx_dir)
# CMake builds the std module from libc++'s std.cppm, and also synthesizes its
# BMI with each consumer's flags; clang flags libc++'s own `export module std;`
# as a reserved name, which first-party -Werror would make fatal. Remove when
# CMake/clang stop diagnosing the standard library's own module.
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libc++ -Wno-reserved-module-identifier")
set(_ce_link_flags "-stdlib=libc++ -L${_ce_libcxx_dir} -Wl,-rpath,${_ce_libcxx_dir}")
if(EXISTS "${CENTURION_ENGINE_LLVM_ROOT}/lib/unwind")
  # Homebrew LLVM's libc++ expects its bundled libunwind.
  string(APPEND _ce_link_flags " -L${CENTURION_ENGINE_LLVM_ROOT}/lib/unwind -lunwind")
endif()
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_ce_link_flags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_ce_link_flags}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_ce_link_flags}")
