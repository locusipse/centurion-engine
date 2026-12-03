# The start-and-forget example (README.md): S7 in docs/use-cases.md.
centurion_engine_add_example(start-and-forget
  INTERFACES gallery.cppm
  SOURCES gallery.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
