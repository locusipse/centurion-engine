/// @file
/// @brief Adds the engine's command families to a binary.
module centurion.engine.commands;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;
import centurion.engine.commands.handlers.bundle;
import centurion.engine.commands.handlers.definition;
import centurion.engine.commands.handlers.db;
import centurion.engine.commands.handlers.interaction;
import centurion.engine.commands.handlers.run;
import centurion.engine.commands.handlers.script;
import centurion.engine.commands.handlers.serve;

namespace centurion::engine::commands {

auto add_commands(cli::application& application, runtime::runtime_options const& base, std::span<family const> families)
    -> std::expected<void, std::string> {
  return add_commands(application, base, global_defaults{}, families);
}

auto add_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults,
                  std::span<family const> families) -> std::expected<void, std::string> {
  for (auto const chosen : families) {
    auto added = std::expected<void, std::string>{};
    switch (chosen) {
    case family::db:
      added = handlers::add_db_commands(application, base, defaults);
      break;
    case family::bundle:
      added = handlers::add_bundle_commands(application, base, defaults);
      break;
    case family::script:
      added = handlers::add_script_commands(application, base, defaults);
      break;
    case family::definition:
      added = handlers::add_definition_commands(application, base, defaults);
      break;
    case family::run:
      added = handlers::add_run_commands(application, base, defaults);
      break;
    case family::interaction:
      added = handlers::add_interaction_commands(application, base, defaults);
      break;
    case family::serve:
      added = handlers::add_serve_commands(application, base, defaults);
      break;
    }
    if (!added) {
      return added;
    }
  }
  return {};
}

} // namespace centurion::engine::commands
