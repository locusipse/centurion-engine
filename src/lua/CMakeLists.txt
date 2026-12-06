# The sandboxed Lua evaluator: replays a run's history against its frozen
# source and stops at its next durable command.
centurion_engine_add_module(lua
  LAYER domain
  DOMAIN lua
  INTERFACES lua.cppm
  PRIVATE_INTERFACES sandbox.cppm
  SOURCES lua.cpp sandbox.cpp regex.cpp
  DEPS centurion_engine::capability centurion_engine::extension centurion_engine::json centurion_engine::store
       centurion_engine::workflow
  PRIVATE_DEPS centurion_engine::async centurion_engine::crypto Lua::Lua re2::re2
  TEST_DEPS SQLite::SQLite3)
