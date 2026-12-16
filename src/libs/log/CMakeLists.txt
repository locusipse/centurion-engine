# Engine logging (replaces the earlier private logging module): levels, a replaceable sink, and a default
# Quill stderr sink. Quill stays private to the implementation unit.
centurion_engine_add_module(log
  LAYER lib
  INTERFACES log.cppm
  SOURCES log.cpp
  PRIVATE_DEPS quill::quill)
