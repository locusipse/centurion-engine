/// @file
/// @brief Assembles the `centurion-workflow` command tree from its handler families.
export module centurion.engine.cmd.centurion_workflow.application;

import std;
import centurion.engine.cli;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

/// Builds the application: the global options and the db, bundle, script, run and serve families.
/// @param base The runtime composition each invocation starts from (the database comes from
///             `--database`).
/// @return The application, or the first registration failure.
export auto make_application(runtime::runtime_options const& base) -> std::expected<cli::application, std::string>;

/// Builds the application with other defaults than `commands::centurion_workflow_defaults`, such as a test's daemon
/// command.
/// @param base The runtime composition each invocation starts from.
/// @param defaults The global options' defaults and the daemon command.
/// @return The application, or the first registration failure.
export auto make_application(runtime::runtime_options const& base, commands::global_defaults const& defaults)
    -> std::expected<cli::application, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow
