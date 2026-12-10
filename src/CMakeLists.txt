# First-party targets. Libraries come before the domains and commands that
# use them. See the engine's architecture (in products) for the layers and module names.

add_subdirectory(libs)
add_subdirectory(store)
add_subdirectory(workflow)
add_subdirectory(activity)
add_subdirectory(extension)
add_subdirectory(capability)
add_subdirectory(lua)
add_subdirectory(scheduler)
add_subdirectory(runtime)
add_subdirectory(transport)
add_subdirectory(client)
add_subdirectory(commands)
add_subdirectory(cmds/centurion-workflow)

# Small consumers of the engine, each a binary with its own tests
# (src/examples/README.md). A consumer that builds the engine as a subproject
# doesn't build them unless it asks.
option(CENTURION_ENGINE_BUILD_EXAMPLES "Build the examples under src/examples/" ${PROJECT_IS_TOP_LEVEL})
if(CENTURION_ENGINE_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# Domain edges (the engine's architecture): every engine domain builds on the store.
centurion_engine_allow_domain_dependency(workflow store)
centurion_engine_allow_domain_dependency(activity store)
centurion_engine_allow_domain_dependency(extension store)
centurion_engine_allow_domain_dependency(extension activity)
centurion_engine_allow_domain_dependency(lua store)
centurion_engine_allow_domain_dependency(lua workflow)
centurion_engine_allow_domain_dependency(lua extension)
# Capabilities (ADR-0030) read a run's grants from the store.
centurion_engine_allow_domain_dependency(capability store)
foreach(_ce_domain IN ITEMS store workflow activity)
  centurion_engine_allow_domain_dependency(scheduler ${_ce_domain})
endforeach()
foreach(_ce_domain IN ITEMS store workflow activity extension capability lua scheduler)
  centurion_engine_allow_domain_dependency(runtime ${_ce_domain})
endforeach()
# The command families (ADR-0025) drive the runtime and read what it stores.
foreach(_ce_domain IN ITEMS store workflow extension scheduler runtime transport client)
  centurion_engine_allow_domain_dependency(commands ${_ce_domain})
endforeach()
# Remote workers (ADR-0028) are proxy extensions the transport registers and resolves.
foreach(_ce_domain IN ITEMS store activity extension capability runtime)
  centurion_engine_allow_domain_dependency(transport ${_ce_domain})
endforeach()
