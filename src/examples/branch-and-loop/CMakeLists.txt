# The branch-and-loop example (README.md): S3 and S4 in docs/use-cases.md.
centurion_engine_add_example(branch-and-loop
  INTERFACES review.cppm
  SOURCES review.cpp
  DEPS
    centurion_engine::activity
    centurion_engine::async
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store
    centurion_engine::workflow)
