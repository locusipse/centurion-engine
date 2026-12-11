/// @file
/// @brief The `serve` command family: recover, then run workflows until interrupted.
export module centurion.engine.commands.handlers.serve;

import std;
import centurion.engine.cli;
import centurion.engine.commands.context;
import centurion.engine.runtime;

namespace centurion::engine::commands::handlers {

/// Registers the `serve` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @param defaults The binary's defaults, which the invocation context carries.
/// @return Success, or the first registration failure.
export auto add_serve_commands(cli::application& application, runtime::runtime_options const& base,
                               global_defaults const& defaults) -> std::expected<void, std::string>;

} // namespace centurion::engine::commands::handlers
