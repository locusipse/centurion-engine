# Third-party dependencies.
#
# Every `CPMAddPackage(...)` this project ever adds lives here, pinned by
# `URL` + `URL_HASH SHA256=...` release archives — never
# `GIT_REPOSITORY`/submodules/`FetchContent`/`find_package` for application
# deps. Same rule and same mechanism as planar's cmake/dependencies.cmake.
# Sources are cached under `vendor/` via CPM_SOURCE_CACHE and committed, so
# a configured build never touches the network again.
#
# etcli's dependency budget is deliberately near-zero and is expected to
# stay that way: a library that promises no dynamic allocation and no
# headers cannot afford to inherit a dependency that provides neither. The
# only entry is the test framework, which never links into the shipped
# library (cmake/module.cmake's etcli_test()).

set(CPM_SOURCE_CACHE "${CMAKE_CURRENT_SOURCE_DIR}/vendor" CACHE PATH
  "Where CPM caches and this repository commits vendored dependency sources")

# Bootstrap cmake/CPM.cmake on first configure if it is not checked in yet.
# Pinned to the EXACT version + hash of the CPM.cmake committed at
# cmake/CPM.cmake — never releases/latest, which is a moving target that
# could silently bootstrap a different CPM than the one the
# CPMAddPackage() calls below were verified against.
set(_etcli_cpm_version "0.43.1")
set(_etcli_cpm_sha256 "1c40fc102ce9625d7de7eb14f541cab30cc3138dca627f0b0ec40293ce6c2934")
set(_etcli_cpm_file "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CPM.cmake")
if(NOT EXISTS "${_etcli_cpm_file}")
  message(STATUS "Downloading pinned CPM.cmake v${_etcli_cpm_version} -> ${_etcli_cpm_file}")
  file(DOWNLOAD
    "https://github.com/cpm-cmake/CPM.cmake/releases/download/v${_etcli_cpm_version}/CPM.cmake"
    "${_etcli_cpm_file}"
    STATUS _etcli_cpm_status
    EXPECTED_HASH SHA256=${_etcli_cpm_sha256}
    TLS_VERIFY ON)
  list(GET _etcli_cpm_status 0 _etcli_cpm_status_code)
  if(NOT _etcli_cpm_status_code EQUAL 0)
    file(REMOVE "${_etcli_cpm_file}")
    list(GET _etcli_cpm_status 1 _etcli_cpm_status_msg)
    message(FATAL_ERROR "Failed to download CPM.cmake v${_etcli_cpm_version}: ${_etcli_cpm_status_msg}")
  endif()
endif()
unset(_etcli_cpm_file)
unset(_etcli_cpm_version)
unset(_etcli_cpm_sha256)

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CPM.cmake")

# --- Catch2 v3 --------------------------------------------------------------
#
# Same 3.15.3 pin planar uses, so the two trees agree on assertion
# semantics and on the extras/Catch.cmake that registers TEST_CASEs with
# ctest. SYSTEM YES exempts its headers from -Werror; EXCLUDE_FROM_ALL YES
# keeps its install rules and optional targets out of the default build.
#
# Only fetched when tests are being built — a consumer pulling etcli in via
# CPM gets the library and nothing else.
if(ETCLI_BUILD_TESTS)
  CPMAddPackage(
    NAME Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.15.3.tar.gz
    URL_HASH SHA256=b0299ae552918220a7a6e21e7de5b714777f4e8c883fb70c4bb23fe01df8c6e3
    SYSTEM YES
    EXCLUDE_FROM_ALL YES
  )
  if(Catch2_ADDED)
    set(ETCLI_CATCH2_SOURCE_DIR "${Catch2_SOURCE_DIR}" CACHE INTERNAL
      "Catch2 source tree, for extras/Catch.cmake (cmake/module.cmake)")
  endif()
endif()
