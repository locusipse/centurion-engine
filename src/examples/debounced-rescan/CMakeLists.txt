# The debounced-rescan example (README.md): S12 in docs/use-cases.md.
centurion_engine_add_example(debounced-rescan
  INTERFACES rescan.cppm
  SOURCES rescan.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::scheduler
    centurion_engine::store)
