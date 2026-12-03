# What the examples share (src/examples/README.md): activities as plain
# functions, result helpers, running a script to settlement, a scratch directory.
centurion_engine_add_module(example_support
  LAYER example
  INTERFACES support.cppm
  SOURCES support.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store
  PRIVATE_DEPS
    centurion_engine::crypto
    centurion_engine::scheduler)
