# Central third-party package declarations. Vendored packages are pinned by
# archive URL and SHA256 and committed under vendor/.
#
# Each extraction phase adds only the packages its modules use (see
# docs/extraction-plan.md section 6). Updating a package: change VERSION, URL
# and URL_HASH together, `git rm` the old vendor/<name>/<hash>/ tree and its
# .hash file, reconfigure from a fresh build directory, run the tests, and
# commit the new tree with `git add -f`. See docs/dependencies.md.

include_guard(GLOBAL)

set(CPM_SOURCE_CACHE "${PROJECT_SOURCE_DIR}/vendor" CACHE PATH "Committed third-party source cache")
# Built as a subproject, the consumer has usually set this cache variable to its
# own vendor/ first. The engine's packages are committed here, so a normal
# variable (visible to the engine's directories only) points CPM back at them;
# without it CPM downloads them into the consumer's tree. A package both pin
# (Glaze) is added once, by whichever project declares it first.
if(NOT PROJECT_IS_TOP_LEVEL)
  set(CPM_SOURCE_CACHE "${PROJECT_SOURCE_DIR}/vendor")
endif()
# Never substitute an ambient installation for a pinned package.
set(CPM_USE_LOCAL_PACKAGES OFF CACHE BOOL "" FORCE)
set(CPM_LOCAL_PACKAGES_ONLY OFF CACHE BOOL "" FORCE)

# CPM.cmake v0.43.2, from
# https://github.com/cpm-cmake/CPM.cmake/releases/download/v0.43.2/CPM.cmake
# SHA256 49a3bef91ceb65bb66d57255e12d1ffd22abc2f6408fa9fe4534c544a2f232aa
include("${CMAKE_CURRENT_LIST_DIR}/CPM.cmake")

# Botan: SHA-256/384, the system CSPRNG, base64 and constant-time comparison,
# used only through centurion.engine.crypto. https://botan.randombit.net
#
# Botan has no CMake build. The pristine release archive is vendored
# (DOWNLOAD_ONLY), and a minimized amalgamation (only the modules named below
# and their dependencies) is generated at configure time by upstream's
# configure.py into the build tree, then compiled as a static library.
# Generation is per target architecture (hardware SHA-2 on arm64 and x86_64),
# needs python3, touches no network and never writes into vendor/
# (Centurion ADR-0024).
CPMAddPackage(
  NAME botan
  VERSION 3.12.0
  URL "https://github.com/randombit/botan/archive/3.12.0.tar.gz"
  URL_HASH "SHA256=cf152f47723876a7b8544925fc37183089933b95b9b30f41e79ab2f263ab7995"
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)
if(botan_ADDED)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(_ce_botan_modules "sha2_32,sha2_64,hex,base64,system_rng")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    string(APPEND _ce_botan_modules ",sha2_32_armv8,sha2_64_armv8")
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    string(APPEND _ce_botan_modules ",sha2_32_x86,sha2_64_x86")
  endif()
  set(_ce_botan_work "${CMAKE_BINARY_DIR}/botan-amalgamation-3.12.0")
  set(_ce_botan_stamp "${_ce_botan_work}/modules.stamp")
  set(_ce_botan_regenerate YES)
  if(EXISTS "${_ce_botan_stamp}" AND EXISTS "${_ce_botan_work}/botan_all.cpp")
    file(READ "${_ce_botan_stamp}" _ce_botan_previous)
    if(_ce_botan_previous STREQUAL _ce_botan_modules)
      set(_ce_botan_regenerate NO)
    endif()
  endif()
  if(_ce_botan_regenerate)
    file(MAKE_DIRECTORY "${_ce_botan_work}")
    message(STATUS "Generating Botan amalgamation (modules: ${_ce_botan_modules})")
    execute_process(
      COMMAND
        "${Python3_EXECUTABLE}" "${botan_SOURCE_DIR}/configure.py"
        --minimized-build "--enable-modules=${_ce_botan_modules}" --amalgamation
        --without-documentation --build-targets=static --cc=clang
        "--cc-bin=${CMAKE_CXX_COMPILER}"
      WORKING_DIRECTORY "${_ce_botan_work}"
      RESULT_VARIABLE _ce_botan_result
      OUTPUT_VARIABLE _ce_botan_output
      ERROR_VARIABLE _ce_botan_output)
    if(NOT _ce_botan_result EQUAL 0)
      message(FATAL_ERROR "Botan amalgamation generation failed:\n${_ce_botan_output}")
    endif()
    file(WRITE "${_ce_botan_stamp}" "${_ce_botan_modules}")
  endif()
  add_library(centurion_engine_botan STATIC "${_ce_botan_work}/botan_all.cpp")
  add_library(Botan::Botan ALIAS centurion_engine_botan)
  target_compile_features(centurion_engine_botan PRIVATE cxx_std_20)
  target_include_directories(centurion_engine_botan SYSTEM PUBLIC "${_ce_botan_work}")
endif()

# uuidv7-h: a single-header RFC 9562 UUIDv7 primitive; centurion.engine.crypto
# supplies the clock, CSPRNG bytes and state. https://github.com/LiosK/uuidv7-h
CPMAddPackage(
  NAME uuidv7
  VERSION 0.1.6
  URL "https://github.com/LiosK/uuidv7-h/archive/refs/tags/v0.1.6.tar.gz"
  URL_HASH "SHA256=c4daf5690b1959f2f6eb14c5514a979f455a9bf90fb849033ba44cbf8c2973d9"
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)
if(uuidv7_ADDED)
  add_library(centurion_engine_uuidv7 INTERFACE)
  add_library(Uuidv7::Uuidv7 ALIAS centurion_engine_uuidv7)
  target_include_directories(centurion_engine_uuidv7 SYSTEM INTERFACE "${uuidv7_SOURCE_DIR}")
endif()

# SQLite: the engine's durable store, used through centurion.engine.store.sqlite.
# https://sqlite.org. The amalgamation has no CMake build; it is compiled here
# with the options Centurion used.
CPMAddPackage(
  NAME sqlite
  VERSION 3.53.3
  URL "https://sqlite.org/2026/sqlite-amalgamation-3530300.zip"
  URL_HASH "SHA256=646421e12aac110282ef8cc68f1a62d4bb15fc7b8f09da0b53e29ee690500431"
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)
if(sqlite_ADDED)
  add_library(centurion_engine_sqlite3 STATIC "${sqlite_SOURCE_DIR}/sqlite3.c")
  add_library(SQLite::SQLite3 ALIAS centurion_engine_sqlite3)
  target_include_directories(centurion_engine_sqlite3 SYSTEM PUBLIC "${sqlite_SOURCE_DIR}")
  target_compile_definitions(centurion_engine_sqlite3
    PRIVATE SQLITE_THREADSAFE=1 SQLITE_DEFAULT_FOREIGN_KEYS=1 SQLITE_DQS=0
            SQLITE_OMIT_LOAD_EXTENSION=1 SQLITE_USE_URI=1)
endif()

# Lua 5.5.0: the workflow language, embedded by centurion.engine.lua.
# https://www.lua.org. The release has no CMake build; it is compiled here as a
# static library. Only lua-5.5-v5 opens standard libraries, and only a subset
# of base, string, table, utf8 and math (ADR-0007), so the I/O, OS, debug,
# package and coroutine libraries are compiled but never reachable from scripts.
#
# table.sort picks a random pivot for long arrays, seeded from the clock and a
# stack address, which would make the order of equal elements differ between
# evaluations of one run. l_randomizePivot is Lua's configuration macro for that
# seed; it is fixed here to a constant, so sorting is deterministic and still
# not trivially quadratic on sorted input.
#
# Lua is compiled as C++, which Lua supports: lua_error then throws instead of
# calling longjmp, so the destructors of C++ objects in host functions run when
# a script error unwinds through them. Compiled as C, every script error raised
# from a host function holding a std::string leaked it.
CPMAddPackage(
  NAME lua
  VERSION 5.5.0
  URL "https://www.lua.org/ftp/lua-5.5.0.tar.gz"
  URL_HASH "SHA256=57ccc32bbbd005cab75bcc52444052535af691789dba2b9016d5c50640d68b3d"
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)
if(lua_ADDED)
  set(_ce_lua_sources
      lapi.c lauxlib.c lbaselib.c lcode.c lcorolib.c lctype.c ldblib.c ldebug.c ldo.c ldump.c lfunc.c lgc.c
      linit.c liolib.c llex.c lmathlib.c lmem.c loadlib.c lobject.c lopcodes.c loslib.c lparser.c lstate.c
      lstring.c lstrlib.c ltable.c ltablib.c ltm.c lundump.c lutf8lib.c lvm.c lzio.c)
  list(TRANSFORM _ce_lua_sources PREPEND "${lua_SOURCE_DIR}/src/")
  set_source_files_properties(${_ce_lua_sources} PROPERTIES LANGUAGE CXX)
  add_library(centurion_engine_lua_c STATIC ${_ce_lua_sources})
  set_target_properties(centurion_engine_lua_c PROPERTIES CXX_STANDARD 20 CXX_SCAN_FOR_MODULES OFF)
  add_library(Lua::Lua ALIAS centurion_engine_lua_c)
  target_include_directories(centurion_engine_lua_c SYSTEM PUBLIC "${lua_SOURCE_DIR}/src")
  set_property(SOURCE "${lua_SOURCE_DIR}/src/ltablib.c" APPEND PROPERTY COMPILE_OPTIONS "-Dl_randomizePivot(L)=0x2545F491u")
  # Lua raises errors by throwing from luaD_throw. Under AddressSanitizer an uninstrumented throw leaves the
  # instrumented frames it unwinds poisoned, and a later unwind through them trips ASan's own checks. Compiling
  # ldo.c with ASan makes the throw call __asan_handle_no_return first, which clears that poison.
  if(CENTURION_ENGINE_SANITIZER STREQUAL "address+undefined")
    set_property(SOURCE "${lua_SOURCE_DIR}/src/ldo.c" APPEND PROPERTY COMPILE_OPTIONS -fsanitize=address -fno-omit-frame-pointer)
  endif()
  target_link_libraries(centurion_engine_lua_c PUBLIC ${CMAKE_DL_LIBS})
  if(UNIX)
    target_link_libraries(centurion_engine_lua_c PUBLIC m)
  endif()
endif()

# Abseil LTS 20260817.0: required by RE2 (below), and used by nothing else.
# https://github.com/abseil/abseil-cpp. Built through its own CMake; only the
# targets RE2 links are compiled (EXCLUDE_FROM_ALL). Tests and install rules
# are off.
CPMAddPackage(
  NAME absl
  VERSION 20260817.0
  URL "https://github.com/abseil/abseil-cpp/releases/download/20260817.0/abseil-cpp-20260817.0.tar.gz"
  URL_HASH "SHA256=f7e05179df39c45434cad433f5783840bb3788ef322976f9138bc6b72b3a107d"
  EXCLUDE_FROM_ALL YES
  SYSTEM YES
  OPTIONS
    "ABSL_PROPAGATE_CXX_STD ON"
    "CMAKE_CXX_STANDARD 20"
    "CMAKE_CXX_SCAN_FOR_MODULES OFF"
    "ABSL_BUILD_TESTING OFF"
    "ABSL_BUILD_TEST_HELPERS OFF"
    "ABSL_ENABLE_INSTALL OFF")
if(NOT TARGET absl::strings)
  message(FATAL_ERROR "absl::strings was not provided by vendor/.")
endif()

# RE2 2025-11-05: the regular expressions behind lua-5.5-v5's regex table
# (ADR-0008). https://github.com/google/re2. Linear-time matching, with its own
# Unicode tables. RE2's CMakeLists.txt calls find_package(absl), so it is never
# run: the release is vendored DOWNLOAD_ONLY and its library sources (RE2's own
# RE2_SOURCES list, without ICU) are compiled here against the vendored Abseil.
# Upgrading RE2 means checking that list again, and recording which Unicode
# version its tables move to.
CPMAddPackage(
  NAME re2
  VERSION 2025-11-05
  URL "https://github.com/google/re2/releases/download/2025-11-05/re2-2025-11-05.tar.gz"
  URL_HASH "SHA256=87f6029d2f6de8aa023654240a03ada90e876ce9a4676e258dd01ea4c26ffd67"
  DOWNLOAD_ONLY YES
  EXCLUDE_FROM_ALL YES
  SYSTEM YES)
if(re2_ADDED)
  set(_ce_re2_sources
      re2/bitmap256.cc re2/bitstate.cc re2/compile.cc re2/dfa.cc re2/filtered_re2.cc re2/mimics_pcre.cc re2/nfa.cc
      re2/onepass.cc re2/parse.cc re2/perl_groups.cc re2/prefilter.cc re2/prefilter_tree.cc re2/prog.cc re2/re2.cc
      re2/regexp.cc re2/set.cc re2/simplify.cc re2/tostring.cc re2/unicode_casefold.cc re2/unicode_groups.cc
      util/rune.cc util/strutil.cc)
  list(TRANSFORM _ce_re2_sources PREPEND "${re2_SOURCE_DIR}/")
  add_library(centurion_engine_re2 STATIC ${_ce_re2_sources})
  set_target_properties(centurion_engine_re2 PROPERTIES CXX_STANDARD 20 CXX_SCAN_FOR_MODULES OFF)
  # This Abseil deprecates mutex calls that this RE2 still makes. Third-party code, so only warned about upstream.
  target_compile_options(centurion_engine_re2 PRIVATE -Wno-deprecated-declarations)
  add_library(re2::re2 ALIAS centurion_engine_re2)
  target_include_directories(centurion_engine_re2 SYSTEM PUBLIC "${re2_SOURCE_DIR}")
  # RE2's own list of the Abseil targets it links, less absl::flags, which only
  # util/pcre.cc (not built) uses.
  target_link_libraries(centurion_engine_re2 PUBLIC
    absl::absl_check absl::absl_log absl::base absl::core_headers absl::fixed_array absl::flat_hash_map
    absl::flat_hash_set absl::hash absl::inlined_vector absl::optional absl::span absl::str_format absl::strings
    absl::synchronization)
endif()

# etcli-cpp: the command-line library behind the engine's commands and every binary built on them (ADR-0037). It is a
# first-party library that is a CMake project of its own: its modules `etcli` and `etcli.run` come as `etcli::etcli` and
# `etcli::run`. Interim pin: the commit archive of its main branch, moved to the v0.1.0 tag archive before merge.
CPMAddPackage(
  NAME etcli
  VERSION 0.1.0
  URL "https://github.com/locusipse/etcli-cpp/archive/3c15153d15be8b13665e4ee2f1d5f6caa826d251.tar.gz"
  URL_HASH "SHA256=ab540a6b696f9d5bc06ec45e3938e344734898bd36282e009b582af53d7164cc"
  SYSTEM YES
  EXCLUDE_FROM_ALL YES
  OPTIONS
    "ETCLI_BUILD_TESTS OFF")
if(NOT TARGET etcli::etcli OR NOT TARGET etcli::run)
  message(FATAL_ERROR "etcli::etcli and etcli::run were not provided by vendor/.")
endif()

# CLI11: argument parsing behind centurion.engine.cli (replaces etc.argpcli).
# Header-only; used only in the CLI module's implementation unit.
CPMAddPackage(
  NAME CLI11
  VERSION 2.7.2
  URL "https://codeload.github.com/CLIUtils/CLI11/tar.gz/refs/tags/v2.7.2"
  URL_HASH "SHA256=46eef3101da70852ec7af026e09d485ccee81813331c8c6052d39344443b83da"
  SYSTEM YES
  OPTIONS
    "CLI11_BUILD_TESTS OFF"
    "CLI11_BUILD_EXAMPLES OFF"
    "CLI11_BUILD_DOCS OFF"
    "CLI11_INSTALL OFF")
if(NOT TARGET CLI11::CLI11)
  message(FATAL_ERROR "CLI11::CLI11 was not provided by vendor/.")
endif()

# Glaze: JSON parsing behind centurion.engine.json (replaces etc.json's
# simdjson). Header-only; used only in the module's implementation unit.
CPMAddPackage(
  NAME glaze
  VERSION 9.1.0
  URL "https://codeload.github.com/stephenberry/glaze/tar.gz/refs/tags/v9.1.0"
  URL_HASH "SHA256=55f8a675397c505f9bee6c160e1c26b0085868f185d04d7a7727531fdbff4bd4"
  SYSTEM YES
  OPTIONS
    "glaze_INSTALL OFF"
    "glaze_DEVELOPER_MODE OFF"
    "glaze_BUILD_EXAMPLES OFF")
if(NOT TARGET glaze::glaze)
  message(FATAL_ERROR "glaze::glaze was not provided by vendor/.")
endif()

# Quill: the default stderr sink behind centurion.engine.log (replaces
# etc.log's spdlog). Used only in the module's implementation unit.
CPMAddPackage(
  NAME quill
  VERSION 13.1.0
  URL "https://codeload.github.com/odygrd/quill/tar.gz/refs/tags/v13.1.0"
  URL_HASH "SHA256=a08b93bafc7e712b28eb47e4a1ed9b60fc01ac7fad3ce269f1f100560a506a85"
  SYSTEM YES
  OPTIONS
    "QUILL_BUILD_TESTS OFF"
    "QUILL_BUILD_EXAMPLES OFF"
    "QUILL_ENABLE_INSTALL OFF")
if(NOT TARGET quill::quill)
  message(FATAL_ERROR "quill::quill was not provided by vendor/.")
endif()

if(BUILD_TESTING AND PROJECT_IS_TOP_LEVEL)
  CPMAddPackage(
    NAME Catch2
    VERSION 3.16.1
    URL "https://codeload.github.com/catchorg/Catch2/tar.gz/refs/tags/v3.16.1"
    URL_HASH "SHA256=d16bd1b8b2364918bd472cb216394acb93bde6784890df0d91bccfb3f28d777d"
    SYSTEM YES
    OPTIONS
      "CATCH_INSTALL_DOCS OFF"
      "CATCH_INSTALL_EXTRAS OFF"
      "CATCH_DEVELOPMENT_BUILD OFF")
  if(NOT TARGET Catch2::Catch2WithMain)
    message(FATAL_ERROR "BUILD_TESTING is ON but Catch2::Catch2WithMain was not provided by vendor/.")
  endif()
  list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
  include(Catch)
endif()
