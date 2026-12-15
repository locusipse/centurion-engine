/// @file
/// @brief Assembles the `centurion-workflow` command tree from its handler families.
export module centurion.engine.cmd.centurion_workflow.application;

import std;
import etcli;
import centurion.engine.commands;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

/// The command tree of `centurion-workflow` (ADR-0037): the global options with `commands::centurion_workflow_defaults`
/// and every family of the engine's commands. A constant, so a test can list its commands and options.
export inline constexpr auto tree = commands::declare::cmd(
    {.name_        = "centurion-workflow",
     .summary_     = "Run durable, deterministic Lua workflows",
     .options_     = commands::global_options<commands::centurion_workflow_defaults>(),
     .subcommands_ = commands::declare::subcommands(commands::db_family(), commands::bundle_family(), commands::script_family(),
                                                    commands::definition_family(), commands::run_family(),
                                                    commands::interaction_family(), commands::serve_family())});

/// Runs the command line @p argv selects against the process's streams or any others.
/// @param argv The program name, then its arguments.
/// @param base The runtime composition each invocation starts from (the database comes from `--database`).
/// @param out Standard output.
/// @param err Standard error.
/// @param daemon The daemon the commands start on demand; the default is this binary's own `serve`.
/// @return The command's exit code (docs/cli.md, "Exit codes").
export auto run(std::span<char const* const> argv, runtime::runtime_options const& base, std::ostream& out, std::ostream& err,
                commands::daemon_defaults daemon = {}) -> int;

} // namespace centurion::engine::cmd::centurion_workflow
