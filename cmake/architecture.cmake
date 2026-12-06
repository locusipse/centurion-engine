# Configure-time enforcement of the production dependency graph
# (project-standards cpp/docs/organization.md#dependency-direction):
#
#   cmd / service / tool  ->  domain  ->  lib  ->  third-party
#
# - lib may depend only on other libs.
# - domain may depend on libs, on modules of its own domain, and on modules of
#   another domain only when declared with centurion_engine_allow_domain_dependency().
# - cmd, service and tool may depend on domains and libs, never on each other.
# - The graph of registered targets must be acyclic.
#
# Targets are registered by the helpers in targets.cmake. Test targets are not
# registered: they may compose modules across boundaries, but production
# targets must never link them (checked below).

include_guard(GLOBAL)

set(_ce_layers lib domain cmd service tool example)

function(centurion_engine_register_target target layer)
  if(NOT layer IN_LIST _ce_layers)
    message(FATAL_ERROR "centurion_engine_register_target(${target}): unknown layer '${layer}'")
  endif()
  set_property(GLOBAL APPEND PROPERTY CENTURION_ENGINE_ARCH_TARGETS "${target}")
  set_property(TARGET "${target}" PROPERTY CENTURION_ENGINE_LAYER "${layer}")
endfunction()

function(centurion_engine_register_test_target target)
  set_property(GLOBAL APPEND PROPERTY CENTURION_ENGINE_TEST_TARGETS "${target}")
endfunction()

# Declare that modules of domain <from> may depend on modules of domain <to>.
function(centurion_engine_allow_domain_dependency from to)
  set_property(GLOBAL APPEND PROPERTY CENTURION_ENGINE_ALLOWED_DOMAIN_EDGES "${from}->${to}")
endfunction()

# Direct first-party dependencies of <target>, from both its link and usage
# requirements. Fails on generator expressions naming first-party targets,
# because they cannot be evaluated reliably at configure time.
function(_ce_direct_deps target registered tests out_var)
  get_target_property(link "${target}" LINK_LIBRARIES)
  get_target_property(iface "${target}" INTERFACE_LINK_LIBRARIES)
  set(result "")
  foreach(dep IN LISTS link iface)
    if(NOT dep OR dep MATCHES "-NOTFOUND$")
      continue()
    endif()
    # A PRIVATE dependency of a static library propagates as $<LINK_ONLY:dep>;
    # it is still a plain production edge.
    if(dep MATCHES "^\\$<LINK_ONLY:([^$<>]+)>$")
      set(dep "${CMAKE_MATCH_1}")
    endif()
    if(dep MATCHES "\\$<")
      foreach(candidate IN LISTS registered tests)
        if(dep MATCHES "(^|[^A-Za-z0-9_])${candidate}([^A-Za-z0-9_]|$)")
          message(FATAL_ERROR "Architecture: ${target} links '${dep}'. Generator expressions on first-party targets cannot be checked; link the target directly.")
        endif()
      endforeach()
      continue()
    endif()
    if(dep IN_LIST tests)
      message(FATAL_ERROR "Architecture: production target ${target} depends on test target ${dep}.")
    endif()
    if(dep IN_LIST registered)
      list(APPEND result "${dep}")
    endif()
  endforeach()
  list(REMOVE_DUPLICATES result)
  set(${out_var} "${result}" PARENT_SCOPE)
endfunction()

function(centurion_engine_check_architecture)
  get_property(registered GLOBAL PROPERTY CENTURION_ENGINE_ARCH_TARGETS)
  get_property(tests GLOBAL PROPERTY CENTURION_ENGINE_TEST_TARGETS)
  get_property(allowed GLOBAL PROPERTY CENTURION_ENGINE_ALLOWED_DOMAIN_EDGES)
  set(errors "")

  foreach(target IN LISTS registered)
    get_target_property(layer "${target}" CENTURION_ENGINE_LAYER)
    _ce_direct_deps("${target}" "${registered}" "${tests}" deps)
    set(_deps_${target} "${deps}")

    foreach(dep IN LISTS deps)
      get_target_property(dep_layer "${dep}" CENTURION_ENGINE_LAYER)
      set(ok FALSE)
      if(layer STREQUAL "lib")
        if(dep_layer STREQUAL "lib")
          set(ok TRUE)
        endif()
      elseif(layer STREQUAL "domain")
        if(dep_layer STREQUAL "lib")
          set(ok TRUE)
        elseif(dep_layer STREQUAL "domain")
          get_target_property(from_domain "${target}" CENTURION_ENGINE_DOMAIN)
          get_target_property(to_domain "${dep}" CENTURION_ENGINE_DOMAIN)
          if(from_domain STREQUAL to_domain OR "${from_domain}->${to_domain}" IN_LIST allowed)
            set(ok TRUE)
          endif()
        endif()
      elseif(layer STREQUAL "example")
        # Examples share their support module; nothing else may depend on an example.
        if(dep_layer MATCHES "^(lib|domain|example)$")
          set(ok TRUE)
        endif()
      else() # cmd, service, tool
        if(dep_layer STREQUAL "lib" OR dep_layer STREQUAL "domain")
          set(ok TRUE)
        endif()
      endif()
      if(NOT ok)
        list(APPEND errors "${target} (${layer}) -> ${dep} (${dep_layer})")
      endif()
    endforeach()
  endforeach()

  if(errors)
    list(JOIN errors "\n  " joined)
    message(FATAL_ERROR "Architecture: forbidden production dependencies:\n  ${joined}")
  endif()

  # Cycle detection: repeatedly remove targets that have no remaining
  # dependencies or no remaining dependents. Whatever is left lies on a cycle
  # (targets merely upstream or downstream of a cycle are trimmed away).
  set(remaining "${registered}")
  set(progress TRUE)
  while(remaining AND progress)
    set(progress FALSE)
    set(next "")
    set(depended_on "")
    foreach(target IN LISTS remaining)
      list(APPEND depended_on ${_deps_${target}})
    endforeach()
    foreach(target IN LISTS remaining)
      set(has_deps FALSE)
      foreach(dep IN LISTS _deps_${target})
        if(dep IN_LIST remaining)
          set(has_deps TRUE)
          break()
        endif()
      endforeach()
      if(has_deps AND target IN_LIST depended_on)
        list(APPEND next "${target}")
      else()
        set(progress TRUE)
      endif()
    endforeach()
    set(remaining "${next}")
  endwhile()
  if(remaining)
    list(JOIN remaining ", " joined)
    message(FATAL_ERROR "Architecture: dependency cycle among: ${joined}")
  endif()

  list(LENGTH registered count)
  message(STATUS "Architecture: ${count} production targets checked")
endfunction()
