# Capabilities (ADR-0030): the native interface a host implements to touch the world, the registry of what a
# runtime serves, and the grant check every call passes. The engine ships the interface, never a capability.
centurion_engine_add_module(capability
  LAYER domain
  DOMAIN capability
  INTERFACES capability.cppm
  SOURCES capability.cpp
  DEPS centurion_engine::async centurion_engine::json centurion_engine::store
  PRIVATE_DEPS centurion_engine::crypto)
