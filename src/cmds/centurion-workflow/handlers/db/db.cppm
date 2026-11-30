/// @file
/// @brief The `db` command family of `centurion-workflow`: create and inspect the engine schema.
export module centurion.engine.cmd.centurion_workflow.handlers.db;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow::handlers {

/// Registers the `db` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @return Success, or the first registration failure.
export auto add_db_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::cmd::centurion_workflow::handlers
