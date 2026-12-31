# The engine daemon's transport: the daemon lock and the Unix-socket server over a runtime.
centurion_engine_add_module(transport
  LAYER domain
  DOMAIN transport
  INTERFACES transport.cppm
  PRIVATE_INTERFACES hub.cppm
  SOURCES lock.cpp server.cpp workers.cpp
  DEPS centurion_engine::async centurion_engine::error centurion_engine::extension centurion_engine::runtime
       centurion_engine::store centurion_engine::wire
  PRIVATE_DEPS centurion_engine::activity centurion_engine::capability centurion_engine::crypto centurion_engine::json centurion_engine::notify centurion_engine::telemetry centurion_engine::version
  TEST_DEPS centurion_engine::async centurion_engine::crypto centurion_engine::extension centurion_engine::json
            centurion_engine::store centurion_engine::telemetry centurion_engine::wire
            SQLite::SQLite3)
