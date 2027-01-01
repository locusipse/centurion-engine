add_subdirectory(sqlite)

# The engine schema is embedded in the library from migrations/ at build time.
set(_ce_migrations_dir "${PROJECT_SOURCE_DIR}/migrations")
file(GLOB _ce_migration_scripts CONFIGURE_DEPENDS "${_ce_migrations_dir}/*.sql")
set(_ce_embedded_migrations "${CMAKE_CURRENT_BINARY_DIR}/embedded_migrations.cpp")
add_custom_command(
  OUTPUT "${_ce_embedded_migrations}"
  COMMAND "${CMAKE_COMMAND}" -DSOURCE_DIR=${_ce_migrations_dir} -DOUTPUT=${_ce_embedded_migrations}
          -P "${PROJECT_SOURCE_DIR}/cmake/embed-migrations.cmake"
  DEPENDS ${_ce_migration_scripts} "${PROJECT_SOURCE_DIR}/cmake/embed-migrations.cmake"
  COMMENT "Embedding engine migrations"
  VERBATIM)

# The engine's durable store: schema and repositories.
centurion_engine_add_module(store
  LAYER domain
  DOMAIN store
  INTERFACES store.cppm api.cppm
  PRIVATE_INTERFACES detail.cppm
  SOURCES store.cpp workflow.cpp children.cpp activity.cpp policy.cpp timers.cpp signals.cpp control.cpp interaction.cpp bundle.cpp effect.cpp offline.cpp pool.cpp telemetry.cpp "${_ce_embedded_migrations}"
  DEPS centurion_engine::store_sqlite
  PRIVATE_DEPS centurion_engine::crypto centurion_engine::json centurion_engine::log centurion_engine::telemetry
  TEST_DEPS SQLite::SQLite3 centurion_engine::crypto)
