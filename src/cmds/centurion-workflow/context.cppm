/// @file
/// @brief The `centurion-workflow` invocation context, exit codes and handler signature.
///
/// Every handler in this binary takes the parsed arguments and a `context` and returns an
/// `exit_code`. `bind` adapts one to the CLI library's handler, building the context from the
/// global options (`--database`, `--principal`, `--json`) for each invocation.
export module centurion.engine.cmd.centurion_workflow.context;

import std;
import centurion.engine.cli;
import centurion.engine.runtime;

namespace centurion::engine::cmd::centurion_workflow {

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

/// A handler in this binary.
export using handler = std::function<exit_code(cli::arguments const&, context&)>;

/// Declares the global options on @p application. The database defaults to
/// `$CENTURION_WORKFLOW_DATABASE`, else `centurion-workflow.db`.
/// @param application The application.
/// @return Success, or the registration failure.
export auto add_globals(cli::application& application) -> std::expected<void, std::string>;

/// Adapts @p implementation to the CLI library, opening its context from @p base and the globals.
/// @param base The runtime composition every invocation starts from.
/// @param implementation The handler.
/// @return The CLI library handler.
export [[nodiscard]] auto bind(runtime::runtime_options base, handler implementation) -> cli::handler;

} // namespace centurion::engine::cmd::centurion_workflow
