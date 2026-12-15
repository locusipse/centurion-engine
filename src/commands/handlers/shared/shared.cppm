/// @file
/// @brief Helpers every command family uses: rendering runs and events,
/// reporting failures, reading files, driving a run to settlement, and starting one through a daemon.
export module centurion.engine.commands.handlers.shared;

import std;
import centurion.engine.commands.context;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::commands::handlers {

/// Returns a run status's name.
/// @param status The status.
/// @return Its name, such as `waiting_user`.
export [[nodiscard]] auto status_name(store::run_status status) -> std::string_view;

/// Returns an evaluation status's name.
/// @param status The status.
/// @return Its name, such as `request_interaction`.
export [[nodiscard]] auto evaluation_name(workflow::evaluation_status status) -> std::string_view;

/// Formats a store timestamp as ISO 8601 UTC.
/// @param value The time.
/// @return Text such as `2026-11-29T23:42:39.642Z`.
export [[nodiscard]] auto timestamp_text(store::timestamp value) -> std::string;

/// Returns the exit code a run's status implies.
/// @param status The status.
/// @return `ok`, `run_failed` or `run_waiting`.
export [[nodiscard]] auto run_exit(store::run_status status) -> exit_code;

/// Writes embedded JSON text as a value, or as a string when it does not parse, or null.
/// @param out The writer.
/// @param text The JSON text, if any.
export auto embed(json::writer& out, std::optional<std::string> const& text) -> void;

/// Writes a run as a JSON object.
/// @param out The writer.
/// @param run The run.
export auto run_json(json::writer& out, store::workflow_run const& run) -> void;

/// Writes an event as a JSON object.
/// @param out The writer.
/// @param event The event.
export auto event_json(json::writer& out, store::workflow_event const& event) -> void;

/// Prints a run as text, or as JSON under `--json`.
/// @param invocation The context.
/// @param run The run.
export auto print_run(context& invocation, store::workflow_run const& run) -> void;

/// Ends a command that failed: leaves @p line as the stderr line the failure hook writes, and returns @p code. The
/// line is the whole of it without its newline, such as `error: --input is not JSON` or `blocked: <reason>`.
/// @param invocation The context.
/// @param code The exit code.
/// @param line The stderr line.
/// @return @p code.
export auto refuse(context& invocation, exit_code code, std::string line) -> exit_code;

/// Reports a runtime error; a durable refusal prints as `<code>: <message>`.
/// @param invocation The context.
/// @param failure The error.
/// @return `usage` for an invalid request, else `failure`.
export auto fail(context& invocation, runtime::error const& failure) -> exit_code;

/// Reports a failure message.
/// @param invocation The context.
/// @param message The message.
/// @return `failure`.
export auto fail(context& invocation, std::string_view message) -> exit_code;

/// Opens the runtime the context describes.
/// @param invocation The context.
/// @return The runtime, or its error.
export auto open_runtime(context& invocation) -> std::expected<runtime::runtime, runtime::error>;

/// Reads a whole file.
/// @param path The file.
/// @return Its bytes, or a message.
export auto read_text(std::filesystem::path const& path) -> std::expected<std::string, std::string>;

/// Parses `name` or `name@version`.
/// @param selector The text.
/// @return The name and optional version, or a message.
export auto parse_selector(std::string_view selector)
    -> std::expected<std::pair<std::string, std::optional<std::uint64_t>>, std::string>;

/// Recovers, runs the scheduler until @p run_id settles, and prints the run. A run that nothing in
/// this process can move (it is blocked) prints with the reason on stderr and exits `run_waiting` at once.
/// @param host The runtime.
/// @param invocation The context.
/// @param run_id The run.
/// @param timeout How long to wait.
/// @return The run's exit code, or a failure.
export auto drive(runtime::runtime& host, context& invocation, std::string_view run_id, std::chrono::milliseconds timeout)
    -> exit_code;

/// Returns whether a daemon serves the invocation's database (ADR-0014): its lock is held.
/// @param invocation The context.
/// @return The daemon's pid (0 when its lock file names none), or none when no daemon serves the file.
export [[nodiscard]] auto daemon_pid(context const& invocation) -> std::optional<int>;

/// Returns whether a request goes through a daemon (ADR-0026, "Three ways to run"): under `--daemon auto` always, under
/// `join` when a daemon serves the database, under `never` or with a start's `--local` never.
/// @param invocation The context.
/// @param local Whether a start's `--local` was given.
/// @return Whether to send the request to a daemon.
export [[nodiscard]] auto through_daemon(context const& invocation, bool local = false) -> bool;

/// Starts a run through a daemon (client mode, ADR-0014; on demand, ADR-0026), as the principal `--principal` names
/// (ADR-0027). Under `join` it is the daemon that serves the database; under `auto` that one, or one it starts. Without
/// @p wait it prints the run as started. With it, it follows the run over the socket until it settles, then prints it
/// and exits as `drive` does; a run waiting on an activity the daemon doesn't serve exits `run_waiting` at once, naming
/// the type, as `drive` does in-process. A daemon that retires before it answers is asked again: under `auto` the next
/// one, started on demand; under `join` none, once its lock is released, and the start goes ahead in-process.
/// @param invocation The context.
/// @param op The start operation: `run.start_bundle` or `run.start_script`.
/// @param args_json The operation's args, with its `request_key`.
/// @param wait Whether to follow the run until it settles.
/// @param timeout How long to follow.
/// @return The exit code, or none when the start goes ahead in-process.
export auto start_through_daemon(context& invocation, std::string_view op, std::string const& args_json, bool wait,
                                 std::chrono::milliseconds timeout) -> std::optional<exit_code>;

/// Sends one mutation (`run.signal`, `interaction.answer`, `run.pause`, ...) through a daemon, as
/// `start_through_daemon` does a start, and as the principal `--principal` names.
/// @param invocation The context.
/// @param op The operation.
/// @param args_json Its args, with its `request_key`.
/// @return The operation's result JSON; none when the request goes ahead in-process (under `join`, no daemon serves
///         the database any more); or the exit code of a failure, already reported (a refusal prints as
///         `error: <code>: <message>`, and `invalid` exits with the usage code).
export auto mutate_through_daemon(context& invocation, std::string_view op, std::string const& args_json)
    -> std::expected<std::optional<std::string>, exit_code>;

/// Refuses `--lineage` on a request that goes through a daemon: the protocol's mutations don't take one.
/// @param invocation The context.
/// @param lineage The `--lineage` value, if given.
/// @return The usage error's exit code, or none when the request may go ahead.
export auto refuse_lineage(context& invocation, std::optional<std::string> const& lineage) -> std::optional<exit_code>;

/// Checks a start's `--local` or `--daemon never` against the daemon: refused while one serves the database.
/// @param invocation The context.
/// @param local Whether `--local` was given.
/// @return The refusal's exit code, or none when the start may go ahead.
export auto refuse_local(context& invocation, bool local) -> std::optional<exit_code>;

/// Returns the daemon command a daemon started on demand runs (ADR-0026): the binary's `daemon_command_`, its program
/// resolved next to the running executable when it is a bare name found there, or the running executable with `serve`.
/// @param invocation The context.
/// @return The program and its words, or empty when the running executable can't be found.
export [[nodiscard]] auto daemon_command(context const& invocation) -> std::vector<std::string>;

/// Returns the `welcome.server` the binary's daemon reports: `daemon_settings::server_`, or `centurion-engine` and the
/// engine's version.
/// @param invocation The context.
/// @return The name and version.
export [[nodiscard]] auto daemon_server(context const& invocation) -> std::string;

/// Reads `--timeout` (seconds, at least 1).
/// @param seconds The option's value.
/// @return The timeout.
export [[nodiscard]] constexpr auto wait_timeout(std::uint64_t seconds) -> std::chrono::milliseconds {
  return std::chrono::seconds{static_cast<std::int64_t>(std::clamp<std::uint64_t>(seconds, 1, 31'536'000))};
}

} // namespace centurion::engine::commands::handlers
