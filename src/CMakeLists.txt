# First-party targets. Libraries come before the domains and commands that
# use them. See docs/architecture.md for the layers and module names.

add_subdirectory(libs)
add_subdirectory(store)
add_subdirectory(workflow)
add_subdirectory(activity)
add_subdirectory(extension)
add_subdirectory(lua)
add_subdirectory(scheduler)
add_subdirectory(runtime)
add_subdirectory(cmds/centurion-workflow)

# Domain edges (docs/architecture.md): every engine domain builds on the store.
centurion_engine_allow_domain_dependency(workflow store)
centurion_engine_allow_domain_dependency(activity store)
centurion_engine_allow_domain_dependency(extension store)
centurion_engine_allow_domain_dependency(extension activity)
centurion_engine_allow_domain_dependency(lua store)
centurion_engine_allow_domain_dependency(lua workflow)
centurion_engine_allow_domain_dependency(lua extension)
foreach(_ce_domain IN ITEMS store workflow activity)
  centurion_engine_allow_domain_dependency(scheduler ${_ce_domain})
endforeach()
foreach(_ce_domain IN ITEMS store workflow activity extension lua scheduler)
  centurion_engine_allow_domain_dependency(runtime ${_ce_domain})
endforeach()
