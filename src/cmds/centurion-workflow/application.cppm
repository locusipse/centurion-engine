/// @file
/// @brief Assembles the `centurion-workflow` command tree from its handler families.
export module centurion.engine.cmd.centurion_workflow.application;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

/// Builds the application: the global options and the db, bundle, script, run and serve families.
/// @param base The runtime composition each invocation starts from (the database comes from
///             `--database`).
/// @return The application, or the first registration failure.
export auto make_application(runtime::runtime_options const& base) -> std::expected<cli::application, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow
