# The paced-steps example (README.md): S10 in docs/use-cases.md.
centurion_engine_add_example(paced-steps
  INTERFACES steps.cppm
  SOURCES steps.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::runtime
    centurion_engine::store)
