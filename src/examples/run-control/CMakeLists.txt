# The run-control example (README.md): S18 in docs/use-cases.md.
centurion_engine_add_example(run-control
  INTERFACES control.cppm
  SOURCES control.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::crypto
    centurion_engine::extension
    centurion_engine::runtime
    centurion_engine::store)
