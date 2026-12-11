/// @file
/// @brief The `definition` command family: inspect what an installed workflow definition froze.
export module centurion.engine.commands.handlers.definition;

import std;
import centurion.engine.cli;
import centurion.engine.commands.context;
import centurion.engine.runtime;

namespace centurion::engine::commands::handlers {

/// Registers the `definition` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @param defaults The binary's defaults, which the invocation context carries.
/// @return Success, or the first registration failure.
export auto add_definition_commands(cli::application& application, runtime::runtime_options const& base,
                                    global_defaults const& defaults) -> std::expected<void, std::string>;

} // namespace centurion::engine::commands::handlers
