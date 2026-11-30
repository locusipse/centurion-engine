/// @file
/// @brief Helpers every `centurion-workflow` handler family uses: rendering runs and events,
/// reporting failures, reading files, and driving a run to settlement.
export module centurion.engine.cmd.centurion_workflow.handlers.shared;

import std;
import centurion.engine.cli;
import centurion.engine.cmd.centurion_workflow.context;
import centurion.engine.json;
import centurion.engine.runtime;
import centurion.engine.scheduler;
import centurion.engine.store;
import centurion.engine.workflow;

namespace centurion::engine::cmd::centurion_workflow::handlers {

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

/// Reads `--timeout` (seconds, default 600).
/// @param args The arguments.
/// @return The timeout.
export [[nodiscard]] auto wait_timeout(cli::arguments const& args) -> std::chrono::milliseconds;

} // namespace centurion::engine::cmd::centurion_workflow::handlers
