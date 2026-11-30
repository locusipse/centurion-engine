/// @file
/// @brief The `bundle` command family of `centurion-workflow`: install, list, publish and retire workflow bundles.
export module centurion.engine.cmd.centurion_workflow.handlers.bundle;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow::handlers {

/// Registers the `bundle` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @return Success, or the first registration failure.
export auto add_bundle_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow::handlers
