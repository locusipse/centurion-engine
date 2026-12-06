# The engine daemon's transport (ADR-0014): the daemon lock and the Unix-socket server over a runtime.
centurion_engine_add_module(transport
  LAYER domain
  DOMAIN transport
  INTERFACES transport.cppm
  SOURCES lock.cpp server.cpp
  DEPS centurion_engine::error centurion_engine::runtime
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::json centurion_engine::notify centurion_engine::store centurion_engine::version
               centurion_engine::wire
  TEST_DEPS centurion_engine::json centurion_engine::store centurion_engine::wire)
