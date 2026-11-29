# Formatting uses the selected LLVM installation. Clang-tidy uses the
# LLVM build's compilation database and module artifacts.
#
#   format        rewrite first-party sources in place
#   format-check  fail if any first-party source is not formatted
#   tidy          advisory clang-tidy over first-party sources (build first)

include_guard(GLOBAL)

find_program(CENTURION_ENGINE_CLANG_FORMAT clang-format HINTS "${CENTURION_ENGINE_LLVM_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)

set(_ce_lint_script "${CMAKE_CURRENT_LIST_DIR}/run-lint.cmake")
set(_ce_lint_args
  -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
  -DBUILD_DIR=${PROJECT_BINARY_DIR}
  -DCLANG_FORMAT=${CENTURION_ENGINE_CLANG_FORMAT})

add_custom_target(format
  COMMAND "${CMAKE_COMMAND}" ${_ce_lint_args} -DMODE=format -P "${_ce_lint_script}"
  COMMENT "clang-format (in place)"
  VERBATIM)
add_custom_target(format-check
  COMMAND "${CMAKE_COMMAND}" ${_ce_lint_args} -DMODE=format-check -P "${_ce_lint_script}"
  COMMENT "clang-format (check)"
  VERBATIM)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  find_program(CENTURION_ENGINE_CLANG_TIDY clang-tidy HINTS "${CENTURION_ENGINE_LLVM_ROOT}/bin" NO_DEFAULT_PATH REQUIRED)
  add_custom_target(tidy
    COMMAND "${CMAKE_COMMAND}" ${_ce_lint_args} -DCLANG_TIDY=${CENTURION_ENGINE_CLANG_TIDY} -DMODE=tidy -P "${_ce_lint_script}"
    COMMENT "clang-tidy (advisory)"
    VERBATIM)
endif()
