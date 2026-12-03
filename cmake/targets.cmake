# First-party target helpers. Every production target is created here so that
# language, module, warning and sanitizer policy is uniform and every target is
# registered with the architecture checker. Policy never reaches vendored
# targets.
#
#   centurion_engine_add_module(<name>
#     LAYER lib|domain
#     [DOMAIN <name>]            # required for LAYER domain
#     INTERFACES <file.cppm>...  # exported module interface units and partitions
#     [PRIVATE_INTERFACES <file.cppm>...]  # internal partitions, importable only
#                                          # by this module's own units
#     [SOURCES <file.cpp>...]    # implementation units
#     [DEPS <target>...]         # PUBLIC: imported by the interface
#     [PRIVATE_DEPS <target>...] # used only by implementation units
#     [TEST_DEPS <target>...])   # extra dependencies of the colocated tests
#
#   Creates the static library centurion_engine_<name> and the alias
#   centurion_engine::<name>, which is what consumers link.
#
#   centurion_engine_add_executable(<target>
#     LAYER cmd|service|tool|example
#     ENTRY <main.cpp>           # excluded from the colocated test binary
#     [OUTPUT_NAME <name>]
#     [INTERFACES <file.cppm>...] # the binary's own modules (context, handlers),
#                                 # private to it and compiled into its tests
#     [SOURCES <file>...]
#     [DEPS <target>...]
#     [TEST_DEPS <target>...])
#
# Colocated tests are the *.t.cpp files in the calling directory (for an
# executable, also in its subdirectories, such as handlers/<domain>/). They build into <target>_tests and are registered per case.

include_guard(GLOBAL)

option(CENTURION_ENGINE_WARNINGS_AS_ERRORS "Treat first-party compiler warnings as errors" OFF)
set(CENTURION_ENGINE_SANITIZER "" CACHE STRING
  "Sanitizers for first-party targets and tests: empty, address+undefined, or thread")
set_property(CACHE CENTURION_ENGINE_SANITIZER PROPERTY STRINGS "" "address+undefined" "thread")

set(CENTURION_ENGINE_TEST_TIMEOUT 60 CACHE STRING "Per-case CTest timeout in seconds")

if(CENTURION_ENGINE_SANITIZER STREQUAL "address+undefined")
  set(_ce_sanitizer_flags -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
elseif(CENTURION_ENGINE_SANITIZER STREQUAL "thread")
  set(_ce_sanitizer_flags -fsanitize=thread -fno-omit-frame-pointer)
elseif(CENTURION_ENGINE_SANITIZER STREQUAL "")
  set(_ce_sanitizer_flags "")
else()
  message(FATAL_ERROR "CENTURION_ENGINE_SANITIZER='${CENTURION_ENGINE_SANITIZER}' is not one of: empty, address+undefined, thread")
endif()

function(_ce_apply_policy target)
  set_target_properties("${target}" PROPERTIES
    CXX_STANDARD 26
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    CXX_SCAN_FOR_MODULES ON
    CXX_MODULE_STD ON)
  target_compile_options("${target}" PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Woverloaded-virtual
    -Wimplicit-fallthrough
    $<$<BOOL:${CENTURION_ENGINE_WARNINGS_AS_ERRORS}>:-Werror>)
  if(_ce_sanitizer_flags)
    # PUBLIC so that every executable linking an instrumented library links
    # the sanitizer runtime too.
    target_compile_options("${target}" PUBLIC ${_ce_sanitizer_flags})
    target_link_options("${target}" PUBLIC ${_ce_sanitizer_flags})
  endif()
endfunction()

function(_ce_add_colocated_tests owner)
  cmake_parse_arguments(PARSE_ARGV 1 arg "RECURSE" "" "SOURCES;INTERFACES;LINK")
  if(arg_RECURSE)
    file(GLOB_RECURSE tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.t.cpp")
  else()
    file(GLOB tests CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.t.cpp")
  endif()
  if(NOT tests OR NOT BUILD_TESTING OR NOT PROJECT_IS_TOP_LEVEL)
    return()
  endif()
  if(NOT COMMAND catch_discover_tests)
    message(FATAL_ERROR "${owner} has colocated tests but Catch2 test registration is unavailable.")
  endif()

  set(test_target "${owner}_tests")
  add_executable("${test_target}" ${arg_SOURCES} ${tests})
  if(arg_INTERFACES)
    target_sources("${test_target}"
      PRIVATE
        FILE_SET CXX_MODULES
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
        FILES ${arg_INTERFACES})
  endif()
  _ce_apply_policy("${test_target}")
  target_link_libraries("${test_target}" PRIVATE ${arg_LINK} Catch2::Catch2WithMain)
  centurion_engine_register_test_target("${test_target}")
  set_property(GLOBAL APPEND PROPERTY CENTURION_ENGINE_TEST_EXECUTABLES "$<TARGET_FILE:${test_target}>")

  # PRE_TEST discovery lists cases when CTest runs, keeping builds free of
  # test execution so a no-change build does no work.
  catch_discover_tests("${test_target}"
    TEST_PREFIX "${owner}: "
    DISCOVERY_MODE PRE_TEST
    PROPERTIES
      LABELS "unit;${owner}"
      TIMEOUT "${CENTURION_ENGINE_TEST_TIMEOUT}")
endfunction()

function(centurion_engine_add_module name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "LAYER;DOMAIN" "INTERFACES;PRIVATE_INTERFACES;SOURCES;DEPS;PRIVATE_DEPS;TEST_DEPS")
  set(target "centurion_engine_${name}")
  if(NOT arg_LAYER STREQUAL "lib" AND NOT arg_LAYER STREQUAL "domain")
    message(FATAL_ERROR "centurion_engine_add_module(${name}): LAYER must be lib or domain")
  endif()
  if(arg_LAYER STREQUAL "domain" AND NOT arg_DOMAIN)
    message(FATAL_ERROR "centurion_engine_add_module(${name}): LAYER domain requires DOMAIN")
  endif()
  if(NOT arg_INTERFACES)
    message(FATAL_ERROR "centurion_engine_add_module(${name}): at least one INTERFACES file is required")
  endif()

  add_library("${target}" STATIC)
  add_library("centurion_engine::${name}" ALIAS "${target}")
  target_sources("${target}"
    PUBLIC
      FILE_SET CXX_MODULES
      BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
      FILES ${arg_INTERFACES}
    PRIVATE
      ${arg_SOURCES})
  if(arg_PRIVATE_INTERFACES)
    target_sources("${target}"
      PRIVATE
        FILE_SET internal_modules
        TYPE CXX_MODULES
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
        FILES ${arg_PRIVATE_INTERFACES})
  endif()
  _ce_apply_policy("${target}")
  target_link_libraries("${target}" PUBLIC ${arg_DEPS} PRIVATE ${arg_PRIVATE_DEPS})

  centurion_engine_register_target("${target}" "${arg_LAYER}")
  if(arg_DOMAIN)
    set_property(TARGET "${target}" PROPERTY CENTURION_ENGINE_DOMAIN "${arg_DOMAIN}")
  endif()

  _ce_add_colocated_tests("${target}" LINK "${target}" ${arg_TEST_DEPS})
endfunction()

function(centurion_engine_add_executable target)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "LAYER;ENTRY;OUTPUT_NAME" "INTERFACES;SOURCES;DEPS;TEST_DEPS")
  if(NOT arg_LAYER MATCHES "^(cmd|service|tool|example)$")
    message(FATAL_ERROR "centurion_engine_add_executable(${target}): LAYER must be cmd, service, tool or example")
  endif()
  if(NOT arg_ENTRY)
    message(FATAL_ERROR "centurion_engine_add_executable(${target}): ENTRY is required")
  endif()

  add_executable("${target}" "${arg_ENTRY}" ${arg_SOURCES})
  if(arg_INTERFACES)
    target_sources("${target}"
      PRIVATE
        FILE_SET CXX_MODULES
        BASE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}"
        FILES ${arg_INTERFACES})
  endif()
  _ce_apply_policy("${target}")
  target_link_libraries("${target}" PRIVATE ${arg_DEPS})
  if(arg_OUTPUT_NAME)
    set_property(TARGET "${target}" PROPERTY OUTPUT_NAME "${arg_OUTPUT_NAME}")
  endif()
  set_property(TARGET "${target}" PROPERTY RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
  centurion_engine_register_target("${target}" "${arg_LAYER}")

  # Tools and examples are built and tested here, never installed.
  if(NOT arg_LAYER MATCHES "^(tool|example)$")
    install(TARGETS "${target}" RUNTIME)
  endif()

  # Command and service tests compile the implementation sources with Catch2's
  # entry point instead of the application's main().
  _ce_add_colocated_tests("${target}" RECURSE SOURCES ${arg_SOURCES} INTERFACES ${arg_INTERFACES}
    LINK ${arg_DEPS} ${arg_TEST_DEPS})
endfunction()

# Writes <build>/test-executables.txt, listing every colocated test binary, for
# scripts/check-test-discovery.sh.
function(centurion_engine_write_test_manifest)
  get_property(executables GLOBAL PROPERTY CENTURION_ENGINE_TEST_EXECUTABLES)
  list(JOIN executables "\n" content)
  file(GENERATE OUTPUT "${PROJECT_BINARY_DIR}/test-executables.txt" CONTENT "${content}\n")
endfunction()
