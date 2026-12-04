# The extension registry: consumer-supplied activities with contracts, effect
# classes and durable evidence (Centurion ADR-0041, ADR-0045, ADR-0046, ADR-0052).
centurion_engine_add_module(extension
  LAYER domain
  DOMAIN extension
  INTERFACES extension.cppm
  SOURCES extension.cpp
  DEPS centurion_engine::activity centurion_engine::async centurion_engine::error centurion_engine::store
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::json centurion_engine::log
  TEST_DEPS SQLite::SQLite3)
