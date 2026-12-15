# The custom-cli example (README.md): a binary built on the engine's command families with etcli (ADR-0037).
centurion_engine_add_example(custom-cli
  INTERFACES cli.cppm
  SOURCES cli.cpp
  DEPS
    etcli::etcli
    etcli::run
    centurion_engine::commands
    centurion_engine::runtime
    centurion_engine::store)

# The tests install the example's own bundle.
target_compile_definitions(example_custom_cli_tests PRIVATE CUSTOM_CLI_BUNDLES="${CMAKE_CURRENT_SOURCE_DIR}/bundles")
