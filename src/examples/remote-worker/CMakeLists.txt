# The remote-worker example (README.md): H5 in docs/use-cases.md, a worker process that serves an activity contract
# over the daemon's socket with only the engine's client.
centurion_engine_add_example(remote-worker
  INTERFACES worker.cppm
  SOURCES worker.cpp
  DEPS
    centurion_engine::client
    centurion_engine::json
  TEST_DEPS
    centurion_engine::transport)

# The daemon and the callers are the engine's own binary.
target_compile_definitions(example_remote_worker_tests PRIVATE CENTURION_WORKFLOW="$<TARGET_FILE:centurion_workflow>")
add_dependencies(example_remote_worker_tests centurion_workflow)
