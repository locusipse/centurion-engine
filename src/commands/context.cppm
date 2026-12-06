/// @file
/// @brief The invocation context, exit codes, global options and handler signature the engine's commands share.
///
/// Every command handler takes the parsed arguments and a `context` and returns an
/// `exit_code`. `bind` adapts one to the CLI library's handler, building the context from the
/// global options (`--database`, `--principal`, `--json`) for each invocation.
export module centurion.engine.commands.context;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::commands {

/// Process exit codes. Run outcomes map onto them so scripts can branch on them (docs/cli.md).
export enum class exit_code : std::uint8_t {
  ok          = 0, ///< Success; for a run, it completed.
  failure     = 1, ///< The command failed, or a request was refused.
  usage       = 2, ///< The arguments were invalid.
  run_failed  = 3, ///< The run ended failed, cancelled or nondeterministic.
  run_waiting = 4, ///< The run is waiting on something outside the engine (an answer, a resume).
  diverged    = 5, ///< A replay diverged from the recorded history.
};

/// What a handler works with.
export struct context {
  runtime::runtime_options options_;   ///< The runtime composition, with `--database` applied.
  std::string              principal_; ///< The acting principal (`--principal`).
  bool                     json_{};    ///< Whether `--json` asked for machine-readable output.
  std::ostream&            out_;       ///< Standard output.
  std::ostream&            err_;       ///< Standard error.
};

/// A command handler.
export using handler = std::function<exit_code(cli::arguments const&, context&)>;

/// A binary's defaults for the global options (ADR-0025): each binary names its own database.
export struct global_defaults {
  std::string database_variable_;  ///< The environment variable that names the database, such as `CENTURION_WORKFLOW_DATABASE`.
  std::string database_file_;      ///< The database file when that variable is unset or empty.
  std::string principal_{"local"}; ///< The acting principal when `--principal` is not given.
};

/// `centurion-workflow`'s defaults: `$CENTURION_WORKFLOW_DATABASE`, else `centurion-workflow.db`, as `local`.
export inline global_defaults const centurion_workflow_defaults{
    .database_variable_ = "CENTURION_WORKFLOW_DATABASE", .database_file_ = "centurion-workflow.db", .principal_ = "local"};

/// Declares the global options (`--database`, `--principal`, `--json`) on @p application. The database defaults to
/// the value of `defaults.database_variable_`, else `defaults.database_file_`.
/// @param application The application.
/// @param defaults The binary's defaults.
/// @return Success, or the registration failure.
export auto add_globals(cli::application& application, global_defaults const& defaults) -> std::expected<void, std::string>;

/// Adapts @p implementation to the CLI library, opening its context from @p base and the globals.
/// @param base The runtime composition every invocation starts from.
/// @param implementation The handler.
/// @return The CLI library handler.
export [[nodiscard]] auto bind(runtime::runtime_options base, handler implementation) -> cli::handler;

} // namespace centurion::engine::commands
