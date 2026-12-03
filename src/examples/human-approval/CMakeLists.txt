# The human-approval example (README.md): S9 in docs/use-cases.md.
centurion_engine_add_example(human-approval
  INTERFACES approval.cppm
  SOURCES approval.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::runtime
    centurion_engine::store)
