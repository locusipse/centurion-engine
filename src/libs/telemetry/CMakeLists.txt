# Engine telemetry (ADR-0104): spans, metric points and log records, a batching pipeline, and the first-party
# OTLP/HTTP JSON exporter over a plain TCP socket, and the sink that bridges centurion.engine.log records to OTLP logs. No package is added; JSON goes through centurion.engine.json.
centurion_engine_add_module(telemetry
  LAYER lib
  INTERFACES telemetry.cppm
  SOURCES telemetry.cpp otlp.cpp
  DEPS centurion_engine::error centurion_engine::log
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::json
  TEST_DEPS centurion_engine::json)
