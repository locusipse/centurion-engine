# The capacity-lanes example (README.md): S14 in docs/use-cases.md.
centurion_engine_add_example(capacity-lanes
  INTERFACES lanes.cppm
  SOURCES lanes.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::runtime
    centurion_engine::store)
