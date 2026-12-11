/// @file
/// @brief The `run` command family: start, inspect, control, replay and export workflow runs.
export module centurion.engine.commands.handlers.run;

import std;
import centurion.engine.cli;
import centurion.engine.commands.context;
import centurion.engine.runtime;

namespace centurion::engine::commands::handlers {

/// Registers the `run` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @param defaults The binary's defaults, which the invocation context carries.
/// @return Success, or the first registration failure.
export auto add_run_commands(cli::application& application, runtime::runtime_options const& base, global_defaults const& defaults)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::commands::handlers
