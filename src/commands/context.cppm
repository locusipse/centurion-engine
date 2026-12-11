/// @file
/// @brief The invocation context, exit codes, global options and handler signature the engine's commands share.
///
/// Every command handler takes the parsed arguments and a `context` and returns an
/// `exit_code`. `bind` adapts one to the CLI library's handler, building the context from the
/// global options (`--database`, `--principal`, `--json`, `--daemon`, `--daemon-wait`) for each invocation.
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

/// How a command reaches the daemon that serves its database (ADR-0026, "Three ways to run"): `--daemon`.
export enum class daemon_mode : std::uint8_t {
  never,     ///< `never`: in-process. A start is refused while a daemon serves the database, as `--local` is.
  join,      ///< `join`: through the daemon that serves the database, else in-process (ADR-0014).
  automatic, ///< `auto`: through the daemon that serves the database, else through one started on demand.
};

/// Returns a mode's `--daemon` word.
/// @param mode The mode.
/// @return `never`, `join` or `auto`.
export [[nodiscard]] auto daemon_mode_name(daemon_mode mode) -> std::string_view;

/// Parses a `--daemon` word.
/// @param text `never`, `join` or `auto`.
/// @return The mode, or none for any other word.
export [[nodiscard]] auto parse_daemon_mode(std::string_view text) -> std::optional<daemon_mode>;

/// Parses a duration as the daemon options write it: a whole number with a unit, `ms`, `s`, `m` or `h`, or `0`.
/// @param text Such as `0`, `500ms`, `10s` or `5m`.
/// @return The duration, or none for anything else (a negative, fractional or unitless number, or an overflow).
export [[nodiscard]] auto parse_duration(std::string_view text) -> std::optional<std::chrono::milliseconds>;

/// The binary's daemon (ADR-0026): how its commands reach one, and the command that starts one on demand.
export struct daemon_settings {
  daemon_mode               mode_{daemon_mode::join};        ///< `--daemon`.
  std::chrono::milliseconds wait_{std::chrono::seconds{10}}; ///< `--daemon-wait`: how long to wait for a `welcome`.
  /// The daemon command, as `global_defaults::daemon_command_` gives it; empty means this binary's own `serve`.
  std::vector<std::string>  command_{};
  std::chrono::milliseconds idle_exit_{std::chrono::seconds{60}}; ///< The cooldown a daemon started on demand gets.
  std::string               server_{}; ///< `welcome.server` the binary's daemon reports; empty means the engine's.
};

/// What a handler works with.
export struct context {
  runtime::runtime_options options_;   ///< The runtime composition, with `--database` applied.
  std::string              principal_; ///< The acting principal (`--principal`).
  bool                     json_{};    ///< Whether `--json` asked for machine-readable output.
  std::ostream&            out_;       ///< Standard output.
  std::ostream&            err_;       ///< Standard error.
  daemon_settings          daemon_{};  ///< How to reach the daemon (`--daemon`, `--daemon-wait`, the binary's defaults).
};

/// A command handler.
export using handler = std::function<exit_code(cli::arguments const&, context&)>;

/// A binary's defaults for the global options (ADR-0025): each binary names its own database, and its daemon
/// (ADR-0026).
export struct global_defaults {
  std::string database_variable_;  ///< The environment variable that names the database, such as `CENTURION_WORKFLOW_DATABASE`.
  std::string database_file_;      ///< The database file when that variable is unset or empty.
  std::string principal_{"local"}; ///< The acting principal when `--principal` is not given.
  daemon_mode daemon_mode_{daemon_mode::join}; ///< `--daemon` when not given: `join` keeps ADR-0014's behaviour.
  /// The command that starts the binary's daemon on demand (`--daemon auto`): the program, then the words after the
  /// global options, such as `{"centuriond", "serve"}`. A bare program name is looked up next to the running
  /// executable first, then on `PATH`. The client adds `--database <path>` before the words and `--idle-exit` after
  /// them. Empty means the running executable with `serve`.
  std::vector<std::string>  daemon_command_{};
  std::chrono::milliseconds daemon_idle_exit_{std::chrono::seconds{60}}; ///< The cooldown of a daemon started on demand.
  /// The daemon binary's name and version, such as `centurion 0.2.0`: what `serve` reports in `welcome.server`, and
  /// what `--daemon auto` requires of the daemon it joins. A binary whose daemon is another program gives both the
  /// same. Empty means `centurion-engine` and the engine's version.
  std::string server_{};
};

/// `centurion-workflow`'s defaults: `$CENTURION_WORKFLOW_DATABASE`, else `centurion-workflow.db`, as `local`.
export inline global_defaults const centurion_workflow_defaults{
    .database_variable_ = "CENTURION_WORKFLOW_DATABASE", .database_file_ = "centurion-workflow.db", .principal_ = "local"};

/// Declares the global options (`--database`, `--principal`, `--json`, `--daemon`, `--daemon-wait`) on
/// @p application. The database defaults to the value of `defaults.database_variable_`, else `defaults.database_file_`;
/// `--daemon` to `defaults.daemon_mode_`; `--daemon-wait` to 10 seconds.
/// @param application The application.
/// @param defaults The binary's defaults.
/// @return Success, or the registration failure.
export auto add_globals(cli::application& application, global_defaults const& defaults) -> std::expected<void, std::string>;

/// Adapts @p implementation to the CLI library, opening its context from @p base and the globals. A `--daemon` or
/// `--daemon-wait` it can't parse exits with the usage code before the handler runs.
/// @param base The runtime composition every invocation starts from.
/// @param defaults The binary's defaults: its daemon command, cooldown and server name.
/// @param implementation The handler.
/// @return The CLI library handler.
export [[nodiscard]] auto bind(runtime::runtime_options base, global_defaults const& defaults, handler implementation)
    -> cli::handler;

/// Adapts @p implementation to the CLI library with the default daemon: this binary's own `serve` (ADR-0026).
/// @param base The runtime composition every invocation starts from.
/// @param implementation The handler.
/// @return The CLI library handler.
export [[nodiscard]] auto bind(runtime::runtime_options base, handler implementation) -> cli::handler;

} // namespace centurion::engine::commands
