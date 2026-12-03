# The compensation example (README.md): S8 in docs/use-cases.md.
centurion_engine_add_example(compensation
  INTERFACES booking.cppm
  SOURCES booking.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
