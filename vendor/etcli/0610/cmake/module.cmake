# etcli_library() / etcli_test() — the two target factories this repo uses.
#
# Adapted from the factories of an earlier C++ rewrite of planar, with one
# structural difference worth stating plainly: that build had many internal
# module targets and a layering rule between them, so its planar_module()
# minted one target per module directory. etcli is a single library with one public module name
# (`etcli`) and a set of module partitions, so there is exactly one library
# target here — `etcli`, aliased `etcli::etcli`, the name a consumer links.
#
# Partitions are added to that one target's CXX_MODULES file set. Do NOT
# add a second library target per partition: partitions of one module must
# be built into the same target, and splitting them produces duplicate BMI
# ownership that Ninja's module dependency scan reports as a cycle.
#
# The one exception is a second MODULE, not a partition: `etcli.run` is a
# separate named module with its own target, `etcli_run` (`etcli::run`), which
# links `etcli::etcli` and imports `etcli` (etcli_run_library() below).
# Its partitions all belong to that target, by the same rule.
#
# `etcli.generate` is a third such module, with `etcli_generate` (`etcli::generate`);
# it links `etcli::etcli` and nothing else, and neither other module imports it
# (etcli_generate_library() below).

# etcli_library([INTERFACE <*.cppm>...] [SOURCES <*.cpp>...])
#
# Creates the `etcli` STATIC library and `etcli::etcli` alias. INTERFACE
# files are module interface units (primary + partitions) and go into the
# PUBLIC CXX_MODULES file set so they are installed and consumable.
# SOURCES are module implementation units, which are private by
# construction — a consumer never needs them.
function(etcli_library)
  set(options)
  set(one_value_args)
  set(multi_value_args INTERFACE SOURCES)
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_INTERFACE)
    message(FATAL_ERROR
      "etcli_library(): no INTERFACE units given. A module library with no "
      "interface unit exports nothing and cannot be imported.")
  endif()

  add_library(etcli STATIC)
  add_library(etcli::etcli ALIAS etcli)

  target_sources(etcli
    PUBLIC
      FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES ${ARG_INTERFACE})
  if(ARG_SOURCES)
    target_sources(etcli PRIVATE ${ARG_SOURCES})
  endif()

  set_target_properties(etcli PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    # `import std;` is opted in per-target, never globally — forcing
    # CXX_MODULE_STD onto vendored CPM targets breaks their own configure.
    CXX_MODULE_STD ON
    EXPORT_NAME etcli)

  etcli_apply_warnings(etcli)

  # Recorded for cmake/invariants.cmake, which walks these units to check
  # that the library stays modules-only (no first-party header, no textual
  # standard-library include), and for cmake/install.cmake's export set.
  set_property(GLOBAL PROPERTY ETCLI_LIBRARY_TARGET etcli)
  set_property(GLOBAL PROPERTY ETCLI_INTERFACE_UNITS ${ARG_INTERFACE})
  set_property(GLOBAL PROPERTY ETCLI_IMPLEMENTATION_UNITS ${ARG_SOURCES})
endfunction()

# etcli_run_library(INTERFACE <*.cppm>...)
#
# Creates the `etcli_run` STATIC library and `etcli::run` alias: the second
# module, `etcli.run`. It links `etcli::etcli` PUBLIC, so a consumer that links
# `etcli::run` gets both. INTERFACE files are the primary interface and its
# partitions, relative to the current source directory. They are recorded for
# cmake/invariants.cmake (as paths under src/) and for the install rules.
function(etcli_run_library)
  set(options)
  set(one_value_args)
  set(multi_value_args INTERFACE)
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_INTERFACE)
    message(FATAL_ERROR "etcli_run_library(): no INTERFACE units given.")
  endif()

  add_library(etcli_run STATIC)
  add_library(etcli::run ALIAS etcli_run)

  target_sources(etcli_run
    PUBLIC
      FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES ${ARG_INTERFACE})
  target_link_libraries(etcli_run PUBLIC etcli::etcli)

  set_target_properties(etcli_run PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON
    EXPORT_NAME run)

  etcli_apply_warnings(etcli_run)

  set_property(GLOBAL PROPERTY ETCLI_RUN_LIBRARY_TARGET etcli_run)
  # Paths relative to src/, like the core's, for the invariant walk.
  file(RELATIVE_PATH _run_dir "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}")
  set(_run_units "")
  foreach(_unit IN LISTS ARG_INTERFACE)
    list(APPEND _run_units "${_run_dir}/${_unit}")
  endforeach()
  set_property(GLOBAL PROPERTY ETCLI_RUN_INTERFACE_UNITS ${_run_units})
endfunction()

# etcli_generate_library(INTERFACE <*.cppm>...)
#
# Creates the `etcli_generate` STATIC library and `etcli::generate` alias: the third
# module, `etcli.generate`. It links `etcli::etcli` PUBLIC, and not `etcli::run`:
# the generators write into sinks and know nothing of handlers or writers. INTERFACE
# files are the primary interface and its partitions, relative to the current source
# directory, recorded for cmake/invariants.cmake and the install rules.
function(etcli_generate_library)
  set(options)
  set(one_value_args)
  set(multi_value_args INTERFACE)
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_INTERFACE)
    message(FATAL_ERROR "etcli_generate_library(): no INTERFACE units given.")
  endif()

  add_library(etcli_generate STATIC)
  add_library(etcli::generate ALIAS etcli_generate)

  target_sources(etcli_generate
    PUBLIC
      FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES ${ARG_INTERFACE})
  target_link_libraries(etcli_generate PUBLIC etcli::etcli)

  set_target_properties(etcli_generate PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON
    EXPORT_NAME generate)

  etcli_apply_warnings(etcli_generate)

  set_property(GLOBAL PROPERTY ETCLI_GENERATE_LIBRARY_TARGET etcli_generate)
  file(RELATIVE_PATH _generate_dir "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}")
  set(_generate_units "")
  foreach(_unit IN LISTS ARG_INTERFACE)
    list(APPEND _generate_units "${_generate_dir}/${_unit}")
  endforeach()
  set_property(GLOBAL PROPERTY ETCLI_GENERATE_INTERFACE_UNITS ${_generate_units})
endfunction()

# etcli_apply_warnings(<target>)
#
# The warning set every first-party target gets. Kept in one place so the
# library, its tests, and any future fixture binary cannot drift apart —
# a test binary compiled under weaker warnings than the library is a
# standing invitation for the library's own headers-free invariants to rot
# unnoticed.
#
# The set is argpcli's, carried over deliberately rather than re-derived: the
# ported code was written clean under exactly these flags, so anything this
# set newly complains about after the port is a real difference introduced by
# C++26 or by clang 22, not pre-existing noise. -Wsign-conversion and
# -Wold-style-cast in particular earn their keep in a library that does index
# arithmetic over caller-owned buffers.
function(etcli_apply_warnings target)
  target_compile_options(${target} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:
      -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wold-style-cast
      -Wcast-align -Wunused -Woverloaded-virtual -Wconversion -Wsign-conversion
      -Wnull-dereference -Wdouble-promotion -Wformat=2 -Wimplicit-fallthrough>
    # CXX_MODULE_STD makes CMake synthesize a target that compiles libc++'s own
    # std.cppm using THIS target's flags — and `export module std;` trips
    # -Wreserved-module-identifier, which under -Werror fails a build over a
    # file we neither wrote nor can fix. Carried over from argpcli, which hit
    # the same thing. A distinct flag set produces a distinct synthesized
    # target, so this surfaces the moment any target compiles with flags no
    # other target uses (the fuzz target's sanitizer flags, for instance) —
    # which is why it belongs here rather than on whichever target happened to
    # discover it.
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-reserved-module-identifier>)
  if(ETCLI_WARNINGS_AS_ERRORS)
    target_compile_options(${target} PRIVATE
      $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:-Werror>)
  endif()
endfunction()

# etcli_test(<name> SOURCES <*.cpp>...)
#
# One Catch2 test binary, linking the library. Test sources never compile
# into the library target — same separation planar's planar_module()
# enforces, for the same reason: an allocation-guard override or a test-only
# helper must never end up inside the shipped library.
#
# Catch2 arrives via cmake/dependencies.cmake. If it is missing, WARN and
# skip rather than FATAL_ERROR, so a network-less configure still produces
# a buildable library — degrading the test lane, not the build.
function(etcli_test name)
  set(options)
  set(one_value_args)
  set(multi_value_args SOURCES)
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "etcli_test(${name}): no SOURCES given.")
  endif()

  if(NOT TARGET Catch2::Catch2WithMain)
    message(WARNING
      "etcli_test(${name}): Catch2::Catch2WithMain is not a target — "
      "Catch2 was not vendored or fetched (cmake/dependencies.cmake). "
      "etcli_${name}_tests is NOT built this configure.")
    return()
  endif()

  if(ETCLI_CATCH2_SOURCE_DIR)
    list(APPEND CMAKE_MODULE_PATH "${ETCLI_CATCH2_SOURCE_DIR}/extras")
  endif()
  include(Catch OPTIONAL)

  set(_target "etcli_${name}_tests")
  add_executable(${_target} ${ARG_SOURCES})
  set_target_properties(${_target} PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON)
  etcli_apply_warnings(${_target})
  # Catch2's TEST_CASE expands INTERNAL_CATCH_UNIQUE_NAME, which uses
  # `__COUNTER__` — a compiler extension that clang 22 diagnoses as
  # -Wc2y-extensions under -Wpedantic, so every TEST_CASE is an error under
  # warnings-as-errors. Scoped to test binaries only, never to the library:
  # the point of the strict set is that etcli's own sources stay free of
  # extensions, and a test binary linking a header-only framework is not
  # where that invariant lives. Same shape as planar's -Wno-c23-extensions
  # carve-out for `#embed`.
  target_compile_options(${_target} PRIVATE
    $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>:-Wno-c2y-extensions>)
  target_link_libraries(${_target} PRIVATE Catch2::Catch2WithMain etcli::etcli etcli::run etcli::generate)

  if(COMMAND catch_discover_tests)
    catch_discover_tests(${_target}
      TEST_PREFIX "etcli.${name}."
      PROPERTIES LABELS "${name}")
  else()
    message(WARNING
      "etcli_test(${name}): catch_discover_tests unavailable — ${_target} "
      "is built but its TEST_CASEs are not registered individually with ctest.")
  endif()
endfunction()

# etcli_example(<name> SOURCES <*.cpp>...)
#
# One example program under examples/, linking the library. Examples are real
# consumers: they get the full warning set and no test framework, and ctest
# runs them with fixed arguments (examples/CMakeLists.txt) so a snippet the
# guides quote cannot stop compiling or change behaviour unnoticed.
function(etcli_example name)
  set(options)
  set(one_value_args)
  set(multi_value_args SOURCES)
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "etcli_example(${name}): no SOURCES given.")
  endif()

  add_executable(${name} ${ARG_SOURCES})
  set_target_properties(${name} PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_MODULE_STD ON)
  etcli_apply_warnings(${name})
  target_link_libraries(${name} PRIVATE etcli::etcli etcli::run etcli::generate)
endfunction()
