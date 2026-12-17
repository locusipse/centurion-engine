# test-compile-fail.cmake — assert that a fixture FAILS to compile, for the
# right reason.
#
# Half of what etcli promises is that a malformed declaration is a compile
# error rather than a runtime surprise: a duplicate option name, a positional
# after a variadic one, a capacity overflow. None of that is testable by
# running code, because code that exhibits it does not exist. The only way to
# test it is to try to build something and require the build to fail.
#
# Two failure modes this guards against, and the second is the one that
# matters:
#
#   1. The fixture compiles. The rule it was supposed to violate is no longer
#      enforced — a `static_assert` was deleted, a `consteval` became
#      `constexpr`, a validator started returning true.
#   2. The fixture fails for an UNRELATED reason. A typo, a renamed helper, a
#      changed signature — the build fails, a naive harness reports success,
#      and the rule stops being enforced without anything noticing. Matching a
#      rule-specific marker in the diagnostic is what separates "this failed"
#      from "this failed because of the thing I am testing".
#
# Required: BINARY_DIR, TARGET, MARKER.

foreach(_required IN ITEMS BINARY_DIR TARGET MARKER)
  if(NOT DEFINED ${_required})
    message(FATAL_ERROR "test-compile-fail.cmake requires -D${_required}")
  endif()
endforeach()

execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BINARY_DIR}" --target "${TARGET}"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _stdout
  ERROR_VARIABLE _stderr)

if(_result EQUAL 0)
  message(FATAL_ERROR
    "compile_fail: target ${TARGET} built successfully, but it must NOT "
    "compile — the rule it violates ('${MARKER}') is no longer enforced.")
endif()

set(_diagnostic "${_stdout}\n${_stderr}")
string(FIND "${_diagnostic}" "${MARKER}" _marker_position)
if(_marker_position EQUAL -1)
  message(FATAL_ERROR
    "compile_fail: target ${TARGET} failed to build, but NOT for the expected "
    "reason. The diagnostic does not contain '${MARKER}', so this fixture is "
    "no longer testing the rule it names.\n"
    "--- diagnostic ---\n${_diagnostic}")
endif()

message(STATUS "compile_fail: observed expected failure '${MARKER}'")
