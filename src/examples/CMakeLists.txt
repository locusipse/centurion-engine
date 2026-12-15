# One directory per example; see README.md.

# Adds the example in the calling directory: a binary named <name> from
# main.cpp plus the given modules, linked with the examples' support module.
# EXAMPLE_DIR, the example's source directory, is defined for the binary and
# its tests so they find the example's Lua files without arguments.
function(centurion_engine_add_example name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "INTERFACES;SOURCES;DEPS")
  string(REPLACE "-" "_" id "${name}")
  centurion_engine_add_executable(example_${id}
    LAYER example
    ENTRY main.cpp
    OUTPUT_NAME ${name}
    INTERFACES ${arg_INTERFACES}
    SOURCES ${arg_SOURCES}
    DEPS centurion_engine::example_support ${arg_DEPS})
  foreach(target IN ITEMS example_${id} example_${id}_tests)
    target_compile_definitions(${target} PRIVATE EXAMPLE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
  endforeach()
  # Tests that crash the example run its binary as a separate process.
  target_compile_definitions(example_${id}_tests PRIVATE EXAMPLE_BINARY="$<TARGET_FILE:example_${id}>")
  add_dependencies(example_${id}_tests example_${id})
endfunction()

add_subdirectory(support)
add_subdirectory(hello-activity)
add_subdirectory(branch-and-loop)
add_subdirectory(compensation)
add_subdirectory(start-and-forget)
add_subdirectory(chunked-checkpoint)
add_subdirectory(long-activity)
add_subdirectory(at-most-once)
add_subdirectory(human-approval)
add_subdirectory(run-control)
add_subdirectory(capacity-lanes)
add_subdirectory(shared-daemon)
add_subdirectory(remote-worker)
add_subdirectory(swift-caller)
add_subdirectory(fan-out)
add_subdirectory(retry-backoff)
add_subdirectory(paced-steps)
add_subdirectory(debounced-rescan)
add_subdirectory(lua-activity)
add_subdirectory(custom-cli)
