# The long-activity example (README.md): S17 in docs/use-cases.md.
centurion_engine_add_example(long-activity
  INTERFACES work.cppm
  SOURCES work.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::runtime
    centurion_engine::store)
