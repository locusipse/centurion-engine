# The lua-activity example (README.md): a Lua activity over two toy capabilities.
centurion_engine_add_example(lua-activity
  INTERFACES toys.cppm
  SOURCES toys.cpp
  DEPS
    centurion_engine::async
    centurion_engine::capability
    centurion_engine::extension
    centurion_engine::json
    centurion_engine::runtime
    centurion_engine::store)
