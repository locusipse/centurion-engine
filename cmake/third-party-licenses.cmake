# Licence notices of the vendored packages linked into the engine's binaries,
# installed under licenses/<package>/ by the install component
# `third-party-licenses` (docs/dependencies.md#licence-notices).
#
# Catch2 is test-only and never linked into an installed binary, so it is not
# listed. Lua and SQLite ship no separate notice file: Lua's MIT notice is the
# last comment of src/lua.h and SQLite's public-domain dedication opens
# sqlite3.h, so both are copied out of those headers at configure time.
# Configuring fails when an expected notice is missing, for example after a
# package update that moved or renamed its licence file.
#
# A consumer that builds the engine as a subproject and ships binaries linking
# it can call centurion_engine_install_third_party_licenses() with its own
# component name, or install the same files from vendor/ itself.

include_guard(GLOBAL)

set(_ce_licenses_vendor "${CMAKE_CURRENT_LIST_DIR}/../vendor")
cmake_path(NORMAL_PATH _ce_licenses_vendor)
set(CENTURION_ENGINE_VENDOR_DIR "${_ce_licenses_vendor}" CACHE INTERNAL "")

# <package> <file under vendor/>, one pair per notice file copied as is.
set(CENTURION_ENGINE_THIRD_PARTY_NOTICES
  absl    absl/7ef2/LICENSE
  botan   botan/d9ea/license.txt
  etcli   etcli/2a88/LICENSE
  glaze   glaze/30c4/LICENSE
  quill   quill/254b/LICENSE
  re2     re2/6a04/LICENSE
  uuidv7  uuidv7/395d/LICENSE
  CACHE INTERNAL "")

# Copies the comment block of `header` that contains `marker` to `output`.
function(_ce_extract_notice header first_line last_line marker output)
  if(NOT EXISTS "${header}")
    message(FATAL_ERROR "Licence notice source missing: ${header}")
  endif()
  file(READ "${header}" text)
  string(FIND "${text}" "${marker}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "No licence notice ('${marker}') in ${header}")
  endif()
  string(SUBSTRING "${text}" 0 ${at} before)
  string(FIND "${before}" "${first_line}" start REVERSE)
  string(SUBSTRING "${text}" ${at} -1 after)
  string(FIND "${after}" "${last_line}" length)
  if(start EQUAL -1 OR length EQUAL -1)
    message(FATAL_ERROR "Cannot delimit the licence notice in ${header}")
  endif()
  string(LENGTH "${last_line}" last_length)
  math(EXPR length "${at} - ${start} + ${length} + ${last_length}")
  string(SUBSTRING "${text}" ${start} ${length} notice)
  file(RELATIVE_PATH source "${CENTURION_ENGINE_VENDOR_DIR}/.." "${header}")
  file(WRITE "${output}" "Copied from centurion-engine's ${source}\n\n${notice}\n")
endfunction()

# Installs every notice under licenses/<package>/ in `component`.
function(centurion_engine_install_third_party_licenses component)
  set(vendor "${CENTURION_ENGINE_VENDOR_DIR}")
  set(notices ${CENTURION_ENGINE_THIRD_PARTY_NOTICES})
  list(LENGTH notices count)
  math(EXPR last "${count} - 1")
  foreach(index RANGE 0 ${last} 2)
    math(EXPR file_index "${index} + 1")
    list(GET notices ${index} package)
    list(GET notices ${file_index} file)
    if(NOT EXISTS "${vendor}/${file}")
      message(FATAL_ERROR "Licence notice missing for ${package}: vendor/${file}")
    endif()
    install(FILES "${vendor}/${file}" DESTINATION "licenses/${package}" COMPONENT "${component}")
  endforeach()

  set(generated "${CMAKE_CURRENT_BINARY_DIR}/centurion-engine-licenses")
  _ce_extract_notice("${vendor}/lua/0b10/src/lua.h"
    "/***" "***/" "* Copyright (C) 1994-" "${generated}/lua/LICENSE")
  _ce_extract_notice("${vendor}/sqlite/b9c7/sqlite3.h"
    "/*" "*****" "The author disclaims copyright" "${generated}/sqlite/NOTICE")
  install(FILES "${generated}/lua/LICENSE" DESTINATION "licenses/lua" COMPONENT "${component}")
  install(FILES "${generated}/sqlite/NOTICE" DESTINATION "licenses/sqlite" COMPONENT "${component}")
endfunction()
