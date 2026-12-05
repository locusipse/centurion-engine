# The engine's CLI binary (ADR-0001 item 3; the library is centurion-engine).
# Each handlers/<domain>/ directory owns one command family; handlers/shared/
# holds what several families use. The families are this binary's own: a
# second binary would promote handlers/ to a common level and pick from it.
centurion_engine_add_executable(centurion_workflow
  LAYER cmd
  ENTRY main.cpp
  OUTPUT_NAME centurion-workflow
  INTERFACES
    context.cppm
    application.cppm
    handlers/shared/shared.cppm
    handlers/db/db.cppm
    handlers/bundle/bundle.cppm
    handlers/script/script.cppm
    handlers/run/run.cppm
    handlers/interaction/interaction.cppm
    handlers/serve/serve.cppm
  SOURCES
    context.cpp
    application.cpp
    handlers/shared/shared.cpp
    handlers/db/db.cpp
    handlers/bundle/bundle.cpp
    handlers/script/script.cpp
    handlers/run/run.cpp
    handlers/interaction/interaction.cpp
    handlers/serve/serve.cpp
  DEPS
    centurion_engine::cli
    centurion_engine::runtime
    centurion_engine::scheduler
    centurion_engine::store
    centurion_engine::workflow
    centurion_engine::crypto
    centurion_engine::json
  TEST_DEPS SQLite::SQLite3)
