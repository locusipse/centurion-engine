# The fan-out example (README.md): S6 and S7 in docs/use-cases.md.
centurion_engine_add_example(fan-out
  INTERFACES scan.cppm
  SOURCES scan.cpp
  DEPS
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
