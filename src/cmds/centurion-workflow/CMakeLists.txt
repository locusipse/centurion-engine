# The engine's CLI binary (the library is centurion-engine): every command family from
# centurion.engine.commands with centurion-workflow's defaults.
centurion_engine_add_executable(centurion_workflow
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centurion-workflow
  INTERFACES application.cppm
  SOURCES application.cpp
  DEPS
    etcli::etcli
    etcli::run
    centurion_engine::commands
    centurion_engine::runtime
    centurion_engine::telemetry
  TEST_DEPS
    SQLite::SQLite3
    centurion_engine::version
    centurion_engine::wire
    etcli::etcli
    centurion_engine::client
    centurion_engine::scheduler
    centurion_engine::store
    centurion_engine::transport
    centurion_engine::workflow
    centurion_engine::crypto
    centurion_engine::json)

# The on-demand tests (on_demand.t.cpp) start the built binary as a daemon.
if(TARGET centurion_workflow_tests)
  add_dependencies(centurion_workflow_tests centurion_workflow)
  target_compile_definitions(centurion_workflow_tests PRIVATE CENTURION_WORKFLOW_BINARY="$<TARGET_FILE:centurion_workflow>")
  # The surface test (centurion_workflow.t.cpp) reads the command surface taken before the move to etcli-cpp, and the help test reads
  # the help page quoted in docs/cli.md.
  target_compile_definitions(centurion_workflow_tests PRIVATE
    CENTURION_WORKFLOW_SURFACE="${CMAKE_CURRENT_SOURCE_DIR}/command-surface.txt"
    CENTURION_WORKFLOW_CLI_GUIDE="${PROJECT_SOURCE_DIR}/docs/cli.md")
endif()
