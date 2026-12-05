/// @file
/// @brief The `interaction` command family of `centurion-workflow`: list and answer the questions runs ask.
export module centurion.engine.cmd.centurion_workflow.handlers.interaction;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow::handlers {

/// Registers the `interaction` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @return Success, or the first registration failure.
export auto add_interaction_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow::handlers
