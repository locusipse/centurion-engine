# The engine's command families: the handlers behind `centurion-workflow`, shared with every binary built
# on etcli. Each handlers/<domain>/ directory owns one family; handlers/shared/ holds what several
# families use. docs/cli.md documents the commands once.
centurion_engine_add_module(commands
  LAYER domain
  DOMAIN commands
  INTERFACES
    commands.cppm
    context.cppm
    tree.cppm
    handlers/shared/shared.cppm
    handlers/db/db.cppm
    handlers/bundle/bundle.cppm
    handlers/script/script.cppm
    handlers/definition/definition.cppm
    handlers/run/run.cppm
    handlers/interaction/interaction.cppm
    handlers/pool/pool.cppm
    handlers/serve/serve.cppm
  SOURCES
    context.cpp
    handlers/shared/shared.cpp
    handlers/shared/daemon.cpp
    handlers/db/db.cpp
    handlers/bundle/bundle.cpp
    handlers/script/script.cpp
    handlers/definition/definition.cpp
    handlers/run/run.cpp
    handlers/interaction/interaction.cpp
    handlers/pool/pool.cpp
    handlers/serve/serve.cpp
  DEPS
    etcli::etcli
    etcli::run
    centurion_engine::runtime
    centurion_engine::scheduler
    centurion_engine::store
    centurion_engine::workflow
  PRIVATE_DEPS
    centurion_engine::async
    centurion_engine::client
    centurion_engine::extension
    centurion_engine::transport
    centurion_engine::version
    centurion_engine::wire
    centurion_engine::crypto
    centurion_engine::json)
