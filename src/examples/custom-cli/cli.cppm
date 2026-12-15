/// @file
/// @brief The `custom-cli` example: a consumer's own command line built from some of the engine's command families and
/// a command of its own (ADR-0037).
///
/// The tree is a constant: the global options with this binary's defaults, the `db`, `bundle` and `run` families, and
/// `tally`, which counts the runs the principal owns. `run` builds the handler table from the families' entries and the
/// command's own, and runs it with etcli. `main.cpp` wraps it in a process, and `cli.t.cpp` runs it in the test binary.
/// See `src/examples/README.md`.
export module centurion.engine.example.custom_cli.cli;

import std;
import etcli;
import centurion.engine.commands;

namespace centurion::engine::example::custom_cli {

/// This binary's defaults: `$CUSTOM_CLI_DATABASE`, else `custom-cli.db`, as the principal `local`. It has no `serve`
/// command, so `--daemon` starts at `never`.
export inline constexpr commands::tree_defaults defaults{.database_variable_ = "CUSTOM_CLI_DATABASE",
                                                         .database_file_     = "custom-cli.db",
                                                         .principal_         = "local",
                                                         .daemon_mode_       = commands::daemon_mode::never};

/// The command tree: the global options, three of the engine's families, and `tally`.
export inline constexpr auto tree = commands::declare::cmd(
    {.name_        = "custom-cli",
     .summary_     = "A command line built from some of the engine's commands",
     .options_     = commands::global_options<defaults>(),
     .subcommands_ = commands::declare::subcommands(
         commands::db_family(), commands::bundle_family(), commands::run_family(),
         commands::declare::cmd(
             {.name_    = "tally",
              .summary_ = "count the runs the principal owns",
              .options_ = commands::declare::options(commands::declare::opt({.long_name_   = "--live",
                                                                             .description_ = "only runs that are not finished",
                                                                             .value_       = etcli::value_kind::boolean}))}))});

/// Runs the command line @p argv selects.
/// @param argv The program name, then its arguments.
/// @param out Standard output.
/// @param err Standard error.
/// @return The exit code (docs/cli.md, "Exit codes").
export auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) -> int;

} // namespace centurion::engine::example::custom_cli
