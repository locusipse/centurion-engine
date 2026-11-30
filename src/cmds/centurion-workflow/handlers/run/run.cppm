/// @file
/// @brief The `run` command family of `centurion-workflow`: start, inspect, control, replay and export workflow runs.
export module centurion.engine.cmd.centurion_workflow.handlers.run;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow::handlers {

/// Registers the `run` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @return Success, or the first registration failure.
export auto add_run_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow::handlers
