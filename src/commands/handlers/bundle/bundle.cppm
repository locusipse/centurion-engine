/// @file
/// @brief The `bundle` command family: install, list, publish and retire workflow bundles.
export module centurion.engine.commands.handlers.bundle;

import std;
import centurion.engine.cli;
import centurion.engine.commands.context;
import centurion.engine.runtime;

namespace centurion::engine::commands::handlers {

/// Registers the `bundle` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @param defaults The binary's defaults, which the invocation context carries.
/// @return Success, or the first registration failure.
export auto add_bundle_commands(cli::application& application, runtime::runtime_options const& base,
                                global_defaults const& defaults) -> std::expected<void, std::string>;

} // namespace centurion::engine::commands::handlers
