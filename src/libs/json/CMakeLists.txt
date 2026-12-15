# JSON reading and writing (replaces the earlier private JSON module). Glaze stays private to the
# implementation unit.
centurion_engine_add_module(json
  LAYER lib
  INTERFACES json.cppm
  SOURCES json.cpp
  DEPS centurion_engine::error
  PRIVATE_DEPS glaze::glaze)
