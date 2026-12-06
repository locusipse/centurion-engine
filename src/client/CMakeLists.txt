# The daemon's C++ client (ADR-0014): connect, handshake, call an operation, follow a run, serve as a remote worker.
centurion_engine_add_module(client
  LAYER domain
  DOMAIN client
  INTERFACES client.cppm
  SOURCES client.cpp worker.cpp
  DEPS centurion_engine::error centurion_engine::wire
  PRIVATE_DEPS centurion_engine::json
  TEST_DEPS centurion_engine::async centurion_engine::extension centurion_engine::json centurion_engine::runtime
            centurion_engine::store centurion_engine::transport)
