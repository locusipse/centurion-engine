# The scheduler (ADR-0009): one ordered pass over durable work, and the loop
# that decides when passes run.
centurion_engine_add_module(scheduler
  LAYER domain
  DOMAIN scheduler
  INTERFACES scheduler.cppm
  SOURCES scheduler.cpp
  DEPS centurion_engine::activity centurion_engine::async centurion_engine::error centurion_engine::notify
       centurion_engine::store centurion_engine::workflow
  TEST_DEPS SQLite::SQLite3)
