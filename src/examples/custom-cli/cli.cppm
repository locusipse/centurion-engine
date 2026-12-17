/// @file
/// @brief The `custom-cli` example: a consumer's own command line built from some of the engine's command families and
/// a command of its own.
///
/// The tree is a constant: the global options with this binary's defaults, the `db`, `bundle` and `run` families, `tally`,
/// which counts the runs the principal owns, and `run latest`, which the binary adds to the engine's `run` group. `run` builds
/// the handler table from the families' entries and the command's own, and runs it with etcli. `main.cpp` wraps it in a process,
/// and `cli.t.cpp` runs it in the test binary. See `src/examples/README.md`.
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

/// This binary's capacity profile. It holds the `db`, `bundle` and `run` families, `run latest` and `tally`, 24 commands, so it
/// is smaller than the profile of `centurion-workflow` (40 commands, `commands::tree_capacities`), and its compiled tree and
/// every handler's type are smaller with it. A consumer with more commands than the default holds chooses a larger one in the
/// same way.
export inline constexpr etcli::capacities capacities{.max_name_          = 32,
                                                     .max_text_          = 80,
                                                     .max_aliases_       = 1,
                                                     .max_candidates_    = 4,
                                                     .max_options_       = 6,
                                                     .max_positionals_   = 2,
                                                     .max_group_members_ = 2,
                                                     .max_constraints_   = 1,
                                                     .max_children_      = 16,
                                                     .max_nodes_         = 24};

/// The declaration helpers of that profile.
using declare = commands::declare_for<capacities>;

/// The command tree: the global options, three of the engine's families, `tally`, and `run latest`, a command of its own
/// in the engine's `run` group.
export inline constexpr auto tree =
    declare::cmd({.name_        = "custom-cli",
                  .summary_     = "A command line built from some of the engine's commands",
                  .options_     = commands::global_options<defaults, capacities>(),
                  .subcommands_ = declare::subcommands(
                      commands::db_family<capacities>(), commands::bundle_family<capacities>(),
                      commands::run_family<capacities>(
                          declare::cmd({.name_ = "latest", .summary_ = "show the newest run the principal owns"})),
                      declare::cmd({.name_    = "tally",
                                    .summary_ = "count the runs the principal owns",
                                    .options_ = declare::options(declare::opt({.long_name_   = "--live",
                                                                               .description_ = "only runs that are not finished",
                                                                               .value_       = etcli::value_kind::boolean}))}))});

/// Runs the command line @p argv selects.
/// @param argv The program name, then its arguments.
/// @param out Standard output.
/// @param err Standard error.
/// @return The exit code (docs/cli.md, "Exit codes").
export auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) -> int;

} // namespace centurion::engine::example::custom_cli
