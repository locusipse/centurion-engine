/// @file
/// @brief Implements the command-tree assembly.
module centurion.engine.cmd.centurion_workflow.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

auto make_application(runtime::runtime_options const& base) -> std::expected<cli::application, std::string> {
  return make_application(base, commands::centurion_workflow_defaults);
}

auto make_application(runtime::runtime_options const& base, commands::global_defaults const& defaults)
    -> std::expected<cli::application, std::string> {
  cli::application application("centurion-workflow", "Run durable, deterministic Lua workflows");
  if (auto added = commands::add_globals(application, defaults); !added) {
    return std::unexpected(std::move(added.error()));
  }
  if (auto added = commands::add_commands(application, base, defaults); !added) {
    return std::unexpected(std::move(added.error()));
  }
  return application;
}

} // namespace centurion::engine::cmd::centurion_workflow
