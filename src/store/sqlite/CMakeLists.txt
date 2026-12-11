# The SQLite layer shared by the engine store and consumer repositories
# (ADR-0005): connection, transactions, helpers and the migration runner.
centurion_engine_add_module(store_sqlite
  LAYER domain
  DOMAIN store
  INTERFACES sqlite.cppm
  SOURCES sqlite.cpp
  DEPS centurion_engine::error SQLite::SQLite3
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::telemetry)
