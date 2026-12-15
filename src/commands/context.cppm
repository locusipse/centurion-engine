/// @file
/// @brief The invocation context, exit codes, session and failure reporting the engine's commands share.
///
/// Every command handler runs with a `context` and returns an `exit_code`. A `session` holds what a program gives its
/// command line once: the runtime composition the commands start from, the streams, and the daemon's defaults. It opens
/// a fresh `context` for each invocation from the global options (`--database`, `--principal`, `--json`, `--daemon`,
/// `--daemon-wait`), turns a non-zero exit code into the `etcli::handler_failure` the runner reports, and builds the
/// `etcli::run_options` that report it with the engine's exit codes and stderr text (docs/cli.md, "Exit codes").
export module centurion.engine.commands.context;

import std;
import etcli;
import etcli.run;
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

/// Returns an exit code's name: the `name_` of the `handler_failure` that carries it.
/// @param code The code.
/// @return `ok`, `failure`, `usage`, `run_failed`, `run_waiting` or `diverged`.
export [[nodiscard]] auto exit_code_name(exit_code code) -> std::string_view;

/// Finds the exit code a failure's name stands for.
/// @param name A name `exit_code_name` returned.
/// @return The code, or none for any other name (a consumer's own failure).
export [[nodiscard]] auto exit_code_named(std::string_view name) -> std::optional<exit_code>;

/// How a command reaches the daemon that serves its database (ADR-0026, "Three ways to run"): `--daemon`. The
/// enumerators are in the order of the option's candidates, so a parsed choice's index is the mode.
export enum class daemon_mode : std::uint8_t {
  never,     ///< `never`: in-process. A start is refused while a daemon serves the database, as `--local` is.
  join,      ///< `join`: through the daemon that serves the database, else in-process (ADR-0014).
  automatic, ///< `auto`: through the daemon that serves the database, else through one started on demand.
};

/// Returns a mode's `--daemon` word.
/// @param mode The mode.
/// @return `never`, `join` or `auto`.
export [[nodiscard]] constexpr auto daemon_mode_name(daemon_mode mode) -> std::string_view {
  switch (mode) {
  case daemon_mode::never:
    return "never";
  case daemon_mode::join:
    return "join";
  case daemon_mode::automatic:
    return "auto";
  }
  return "join";
}

/// The binary's daemon (ADR-0026): how its commands reach one, and the command that starts one on demand.
export struct daemon_settings {
  daemon_mode               mode_{daemon_mode::join};        ///< `--daemon`.
  std::chrono::milliseconds wait_{std::chrono::seconds{10}}; ///< `--daemon-wait`: how long to wait for a `welcome`.
  /// The daemon command, as `daemon_defaults::command_` gives it; empty means this binary's own `serve`.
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
  std::ostream&            err_;       ///< Standard error: progress lines a long command writes as it goes.
  daemon_settings          daemon_{};  ///< How to reach the daemon (`--daemon`, `--daemon-wait`, the binary's defaults).
  /// The stderr line a failing handler leaves, without its newline and with its prefix (`error: ...`, `blocked: ...`).
  /// Empty when the handler wrote nothing. `session::finish` hands it to the failure hook.
  std::string failure_{};
};

/// The global options a command line gave, read from the root command's result.
export struct globals {
  std::string_view          database_{};  ///< `--database`.
  std::string_view          principal_{}; ///< `--principal`.
  bool                      json_{};      ///< `--json`.
  daemon_mode               daemon_{};    ///< `--daemon`.
  std::chrono::milliseconds wait_{};      ///< `--daemon-wait`.
};

/// The parts of a binary's defaults that are not in its command tree (ADR-0026): the daemon it starts on demand.
export struct daemon_defaults {
  /// The command that starts the binary's daemon on demand (`--daemon auto`): the program, then the words after the
  /// global options, such as `{"centuriond", "serve"}`. A bare program name is looked up next to the running
  /// executable first, then on `PATH`. The client adds `--database <path>` before the words and `--idle-exit` after
  /// them. Empty means the running executable with `serve`.
  std::vector<std::string>  command_{};
  std::chrono::milliseconds idle_exit_{std::chrono::seconds{60}}; ///< The cooldown of a daemon started on demand.
  /// The daemon binary's name and version, such as `centurion 0.2.0`: what `serve` reports in `welcome.server`, and
  /// what `--daemon auto` requires of the daemon it joins. A binary whose daemon is another program gives both the
  /// same. Empty means `centurion-engine` and the engine's version.
  std::string server_{};
};

/// Writes to a `std::ostream`, as the runner's writers do.
export class ostream_writer {
public:
  /// Wraps @p stream.
  /// @param stream The stream; it must outlive the writer.
  explicit ostream_writer(std::ostream& stream) noexcept;

  /// Writes text.
  /// @param text The characters.
  /// @return False when the stream failed.
  auto operator()(std::string_view text) const -> bool;

  /// Flushes the stream.
  /// @return False when the stream failed.
  auto flush() const -> bool;

private:
  std::ostream* _stream;
};

/// Reads the process environment for the runner. An empty variable is not set: a database variable that is exported
/// empty falls back to the default file, as it always has.
export class process_environment {
public:
  /// Looks a variable up.
  /// @param name The variable's name.
  /// @return Its value, or none when it is unset or empty.
  auto operator()(std::string_view name) const -> std::optional<std::string_view>;
};

/// Reports a handler's failure as the engine's commands always have (docs/cli.md, "Exit codes"): the failure of an
/// `exit_code` writes the stderr line the handler left, if any, and gives that code; any other failure is the runner's
/// own `error: <name>[: <message>]` with its default code.
export class failure_reporter {
public:
  /// Reports one failure.
  /// @param failure The failure the handler returned.
  /// @param err The standard error writer.
  /// @return The exit code, or none for a failure that is not an exit code's.
  auto operator()(etcli::handler_failure const& failure, etcli::writer const& err) const -> std::optional<int>;
};

/// What a program gives its commands once: the runtime composition they start from, the streams, and the daemon's
/// defaults. Command entries (`db_entries`, `run_entries`, ...) are bound to a session, which must outlive them and
/// the run, and is neither copied nor moved: the entries and the runner's options refer to it.
export class session {
public:
  /// Makes a session.
  /// @param base The runtime composition every invocation starts from, including the binary's extensions.
  /// @param out Standard output.
  /// @param err Standard error.
  /// @param daemon The binary's daemon defaults.
  session(runtime::runtime_options base, std::ostream& out, std::ostream& err, daemon_defaults daemon = {});
  session(session const&)                    = delete;
  session(session&&)                         = delete;
  auto operator=(session const&) -> session& = delete;
  auto operator=(session&&) -> session&      = delete;
  ~session()                                 = default;

  /// Opens the context of one invocation from the global options it was given.
  /// @param given The global options.
  /// @return The context: the runtime options with `--database` applied, the principal, the streams and the daemon.
  [[nodiscard]] auto open(globals const& given) const -> context;

  /// Turns a handler's exit code into the result the runner takes.
  /// @param invocation The context the handler ran with; its `failure_` is kept for the failure hook.
  /// @param code The handler's exit code.
  /// @return Success for `ok`, else a failure named for the code that the failure hook maps back to it.
  [[nodiscard]] auto finish(context& invocation, exit_code code) -> etcli::handler_result;

  /// Ends a command line that is not a command: a group without its subcommand, or no command at all.
  /// @param line The stderr line, with its `error:` prefix and without its newline.
  /// @return The usage failure, which the failure hook maps to exit code 2.
  [[nodiscard]] auto usage(std::string line) -> etcli::handler_result;

  /// Builds the options `etcli::run` takes for this session: its streams as the writers, the failure hook, and the
  /// process environment for the options that name a variable.
  /// @param version The text of `--version`; empty leaves the built-in off.
  /// @return The options, which refer to this session.
  [[nodiscard]] auto run_options(std::string_view version = {}) -> etcli::run_options;

private:
  runtime::runtime_options _base;
  std::ostream*            _out;
  std::ostream*            _err;
  daemon_defaults          _daemon;
  ostream_writer           _out_writer;
  ostream_writer           _err_writer;
  process_environment      _environment{};
  failure_reporter         _reporter{};
  std::string              _failure{};
};

} // namespace centurion::engine::commands
