# The chunked-checkpoint example (README.md): S5 in docs/use-cases.md.
centurion_engine_add_example(chunked-checkpoint
  INTERFACES chunks.cppm
  SOURCES chunks.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
