/// @file
/// @brief The `script` command family: check or run a Lua script directly.
export module centurion.engine.commands.handlers.script;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::commands::handlers {

/// Registers the `script` commands on @p application.
/// @param application The application.
/// @param base The runtime composition each invocation starts from.
/// @return Success, or the first registration failure.
export auto add_script_commands(cli::application& application, runtime::runtime_options const& base)
    -> std::expected<void, std::string>;

} // namespace centurion::engine::commands::handlers
