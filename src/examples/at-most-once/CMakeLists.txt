# The at-most-once example (README.md): S16 in docs/use-cases.md.
centurion_engine_add_example(at-most-once
  INTERFACES notify.cppm
  SOURCES notify.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
