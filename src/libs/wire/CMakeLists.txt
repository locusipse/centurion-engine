# The daemon protocol's framing, handshake and message envelope (ADR-0014). No sockets and no workflow
# concepts: the server (transport) and the client both use it, and a client in another language checks
# itself against the golden frames under testdata/.
centurion_engine_add_module(wire
  LAYER lib
  INTERFACES wire.cppm
  SOURCES wire.cpp
  DEPS
    centurion_engine::error
    centurion_engine::json)
if(TARGET centurion_engine_wire_tests)
  target_compile_definitions(centurion_engine_wire_tests PRIVATE
    CENTURION_ENGINE_WIRE_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/testdata/golden")
endif()
