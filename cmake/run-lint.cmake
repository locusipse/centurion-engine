# Script mode (cmake -P) driver for the targets in lint.cmake. Files are
# collected when the target runs, so new sources are picked up without
# reconfiguring. vendor/, external/ and build trees are never scanned.

cmake_minimum_required(VERSION 4.5)

foreach(var SOURCE_DIR BUILD_DIR MODE)
  if(NOT DEFINED ${var})
    message(FATAL_ERROR "run-lint.cmake: ${var} is required")
  endif()
endforeach()

set(roots src)
if(EXISTS "${SOURCE_DIR}/integration_tests")
  list(APPEND roots integration_tests)
endif()
set(files "")
foreach(root IN LISTS roots)
  file(GLOB_RECURSE found
    "${SOURCE_DIR}/${root}/*.cpp"
    "${SOURCE_DIR}/${root}/*.cppm"
    "${SOURCE_DIR}/${root}/*.hpp"
    "${SOURCE_DIR}/${root}/*.h")
  list(APPEND files ${found})
endforeach()
list(SORT files)
if(NOT files)
  message(FATAL_ERROR "run-lint.cmake: no first-party sources found")
endif()

if(MODE STREQUAL "format")
  execute_process(COMMAND "${CLANG_FORMAT}" -i ${files} COMMAND_ERROR_IS_FATAL ANY)
elseif(MODE STREQUAL "format-check")
  execute_process(COMMAND "${CLANG_FORMAT}" --dry-run --Werror ${files} RESULT_VARIABLE result)
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "Formatting differs from .clang-format; run `make fmt`.")
  endif()
elseif(MODE STREQUAL "tidy")
  # Tidy only translation units present in the compilation database; module
  # BMIs must already be built for imports to resolve.
  file(READ "${BUILD_DIR}/compile_commands.json" database)
  string(JSON count LENGTH "${database}")
  set(units "")
  math(EXPR last "${count} - 1")
  foreach(i RANGE ${last})
    string(JSON file GET "${database}" ${i} file)
    if(file IN_LIST files)
      list(APPEND units "${file}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES units)
  execute_process(COMMAND "${CLANG_TIDY}" -p "${BUILD_DIR}" --quiet ${units})
else()
  message(FATAL_ERROR "run-lint.cmake: unknown MODE '${MODE}'")
endif()
