/// @file
/// @brief Implements the command-tree assembly.
module centurion.engine.cmd.centurion_workflow.application;

import std;
import centurion.engine.cmd.centurion_workflow.context;
import centurion.engine.cmd.centurion_workflow.handlers.bundle;
import centurion.engine.cmd.centurion_workflow.handlers.db;
import centurion.engine.cmd.centurion_workflow.handlers.interaction;
import centurion.engine.cmd.centurion_workflow.handlers.run;
import centurion.engine.cmd.centurion_workflow.handlers.script;
import centurion.engine.cmd.centurion_workflow.handlers.serve;

namespace centurion::engine::cmd::centurion_workflow {

auto make_application(runtime::runtime_options const& base) -> std::expected<cli::application, std::string> {
  cli::application application("centurion-workflow", "Run durable, deterministic Lua workflows");
  if (auto added = add_globals(application); !added) {
    return std::unexpected(std::move(added.error()));
  }
  // Help lists the families in this order.
  for (auto const add : {handlers::add_db_commands, handlers::add_bundle_commands, handlers::add_script_commands,
                         handlers::add_run_commands, handlers::add_interaction_commands, handlers::add_serve_commands}) {
    if (auto added = add(application, base); !added) {
      return std::unexpected(std::move(added.error()));
    }
  }
  return application;
}

} // namespace centurion::engine::cmd::centurion_workflow
