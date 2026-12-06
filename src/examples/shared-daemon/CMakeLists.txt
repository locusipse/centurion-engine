# The shared-daemon example (README.md): H3 in docs/use-cases.md.
centurion_engine_add_example(shared-daemon
  INTERFACES daemon.cppm
  SOURCES daemon.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::runtime
    centurion_engine::store
    centurion_engine::transport
  TEST_DEPS
    centurion_engine::client
    centurion_engine::json
    centurion_engine::wire)

# The tests' callers are the engine's own binary.
target_compile_definitions(example_shared_daemon_tests PRIVATE CENTURION_WORKFLOW="$<TARGET_FILE:centurion_workflow>")
add_dependencies(example_shared_daemon_tests centurion_workflow)
