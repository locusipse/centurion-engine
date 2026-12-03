# The hello-activity example (src/examples/README.md): one consumer activity,
# one Lua bundle that calls it, and a binary that runs the bundle.
centurion_engine_add_executable(example_hello_activity
  LAYER example
  ENTRY main.cpp
  OUTPUT_NAME hello-activity
  INTERFACES greeter.cppm
  SOURCES greeter.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::scheduler
    centurion_engine::store)

# The tests run the bundle from the source tree.
target_compile_definitions(example_hello_activity_tests PRIVATE
  HELLO_ACTIVITY_BUNDLES="${CMAKE_CURRENT_SOURCE_DIR}/bundles")
