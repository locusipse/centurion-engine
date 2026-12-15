# etcli_check_invariants() — configure-time enforcement of ADR 0001 (modules
# only) and of ADR 0003 rule 2 (nothing outside the seam names `describe`).
#
# planar has cmake/architecture.cmake walking its module graph for the D15
# layering rule. etcli has one library target, so there is no layering to
# check; what it has instead is a modules-only invariant (ADR 0001) that is
# easy to violate accidentally — one `#include "foo.hpp"` of a first-party
# header, one stray .hpp added "just for the tests", and the no-header
# guarantee is gone with nothing complaining. This walk makes that a
# configure failure rather than a code-review catch.
#
# Deliberately NOT checked here: allocation-freedom (ADR 0002). That is a
# runtime property and is enforced where runtime properties belong — an
# instrumented operator new in the test tree that aborts when armed. A
# configure-time grep for `new` would be theater; the ported allocation
# guard is the real evidence.

function(etcli_check_invariants)
  if(NOT ETCLI_IS_TOP_LEVEL)
    # A consumer building etcli through add_subdirectory/CPM is not
    # authoring it. Their source tree is not ours to police.
    return()
  endif()

  set(_violations "")

  # --- ADR 0001: no first-party header files -------------------------------
  #
  # CONFIGURE_DEPENDS so adding a header re-triggers the glob rather than
  # sailing through until the next clean configure.
  file(GLOB_RECURSE _headers CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/src/*.h"
    "${CMAKE_SOURCE_DIR}/src/*.hpp"
    "${CMAKE_SOURCE_DIR}/src/*.hxx"
    "${CMAKE_SOURCE_DIR}/src/*.ipp"
    "${CMAKE_SOURCE_DIR}/tests/*.h"
    "${CMAKE_SOURCE_DIR}/tests/*.hpp"
    "${CMAKE_SOURCE_DIR}/tests/*.hxx"
    "${CMAKE_SOURCE_DIR}/examples/*.h"
    "${CMAKE_SOURCE_DIR}/examples/*.hpp"
    "${CMAKE_SOURCE_DIR}/examples/*.hxx")
  foreach(_header IN LISTS _headers)
    file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}" "${_header}")
    list(APPEND _violations
      "ADR 0001 violation: first-party header ${_rel} — etcli is "
      "modules-only. Move its contents into a module partition (*.cppm).")
  endforeach()

  # --- ADR 0001: the library's own sources must not include textual std ----
  #
  # Mixing `#include <vector>` with `import std;` in one TU is the single
  # most reliable way to produce an unactionable clang module error, and it
  # silently reintroduces the textual-inclusion cost modules exist to
  # avoid. Test TUs are exempt: Catch2 ships headers, and the
  # include-before-import order they need is itself the documented pattern
  # (see tests/*.cpp header comments).
  get_property(_interface_units GLOBAL PROPERTY ETCLI_INTERFACE_UNITS)
  get_property(_run_units GLOBAL PROPERTY ETCLI_RUN_INTERFACE_UNITS)
  get_property(_generate_units GLOBAL PROPERTY ETCLI_GENERATE_INTERFACE_UNITS)
  list(APPEND _interface_units ${_run_units} ${_generate_units})
  get_property(_impl_units GLOBAL PROPERTY ETCLI_IMPLEMENTATION_UNITS)
  foreach(_unit IN LISTS _interface_units _impl_units)
    set(_path "${CMAKE_SOURCE_DIR}/src/${_unit}")
    if(NOT EXISTS "${_path}")
      list(APPEND _violations
        "etcli_library() declares ${_unit}, which does not exist under src/.")
      continue()
    endif()
    file(STRINGS "${_path}" _std_includes REGEX "^[ \t]*#[ \t]*include[ \t]*<")
    if(_std_includes)
      list(JOIN _std_includes "; " _joined)
      list(APPEND _violations
        "ADR 0001 violation: src/${_unit} includes a textual header "
        "(${_joined}). Library units use `import std;` only.")
    endif()
  endforeach()

  # --- ADR 0003 rule 2: only the seam may name `describe` -------------------
  #
  # The rule that keeps the reflection swap a one-file change. `describe` is
  # the customization point; every other partition is supposed to reach the
  # same information through `fields_of<Spec>()` and the `described` concept,
  # so that giving `describe` a reflection-derived default definition later
  # cannot break anything that bypassed the accessors.
  #
  # A convention nobody checks is a convention that erodes under deadline, and
  # this one erodes invisibly: naming `describe<Spec>` directly compiles fine
  # and works fine today. It only bites at the swap, by which point the
  # offending code is old and trusted. Hence a gate.
  #
  # etcli-introspect.cppm is the seam itself. etcli-derive.cppm is explicitly
  # NOT exempt: it is the partition most tempted to reach past the accessors,
  # and it is the one whose discipline the swap depends on most.
  foreach(_unit IN LISTS _interface_units _impl_units)
    if(_unit STREQUAL "etcli-introspect.cppm")
      continue()
    endif()
    set(_path "${CMAKE_SOURCE_DIR}/src/${_unit}")
    if(NOT EXISTS "${_path}")
      continue()
    endif()
    # Match uses, not the word in prose: `describe<` or `describe <`.
    file(STRINGS "${_path}" _describe_uses REGEX "describe[ \t]*<")
    # Doc comments legitimately discuss the seam by name.
    set(_offending "")
    foreach(_line IN LISTS _describe_uses)
      if(NOT _line MATCHES "^[ \t]*(///|\\*|/\\*|//)")
        list(APPEND _offending "${_line}")
      endif()
    endforeach()
    if(_offending)
      list(JOIN _offending "; " _joined)
      list(APPEND _violations
        "ADR 0003 rule 2 violation: src/${_unit} names `describe` directly "
        "(${_joined}). Reach descriptions through fields_of<Spec>() and "
        "constrain on the `described` concept instead.")
    endif()
  endforeach()

  if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR "etcli invariant check failed:\n  ${_report}")
  endif()
endfunction()
