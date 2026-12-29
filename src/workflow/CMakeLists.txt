# The workflow worker: admits runnable runs, evaluates them through an
# evaluator, and commits their decisions.
centurion_engine_add_module(workflow
  LAYER domain
  DOMAIN workflow
  INTERFACES workflow.cppm
  SOURCES workflow.cpp contract.cpp
  DEPS centurion_engine::async centurion_engine::error centurion_engine::notify centurion_engine::store
  PRIVATE_DEPS centurion_engine::json centurion_engine::log centurion_engine::telemetry
  TEST_DEPS SQLite::SQLite3 centurion_engine::lua centurion_engine::extension centurion_engine::activity)
