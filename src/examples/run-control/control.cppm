/// @file
/// @brief The `run-control` example: pausing, resuming and cancelling a run from another caller.
module;

export module centurion.engine.example.run_control.control;

import std;
import centurion.engine.async;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::run_control {

/// What the steps did, in order: `step <n> done`, or `step <n> cancelled` for a step the run's cancellation
/// interrupted. Shared between the activity's threads and the caller.
export class journal {
  mutable std::mutex       _mutex;
  std::vector<std::string> _lines;
  std::size_t              _started{};

public:
  /// Appends a line.
  /// @param line The line.
  auto add(std::string line) -> void;
  /// Returns the lines so far.
  /// @return A copy.
  [[nodiscard]] auto lines() const -> std::vector<std::string>;
  /// Returns how many steps finished.
  /// @return The count of `done` lines.
  [[nodiscard]] auto done() const -> std::size_t;
  /// Records that a step's attempt started working.
  auto start() -> void;
  /// Returns how many step attempts have started.
  /// @return The count.
  [[nodiscard]] auto started() const -> std::size_t;
};

/// Opens the host: a runtime over @p database serving `example.step@1`, which takes @p step_time and
/// records itself in @p into.
/// @param database The engine's database file.
/// @param step_time How long each step works.
/// @param into Where the steps record themselves.
/// @param on The executor the steps run on; it must outlive the runtime.
/// @return The runtime, or its error.
export [[nodiscard]] auto open_host(std::filesystem::path const& database, std::chrono::milliseconds step_time,
                                    std::shared_ptr<journal> into, async::executor& on)
    -> std::expected<runtime::runtime, runtime::error>;

/// Starts `steps.lua` with @p steps steps, owned by `local`. Call it before the host's scheduler starts.
/// @param host The runtime from `open_host`.
/// @param steps How many steps.
/// @return The run, or the error.
export [[nodiscard]] auto start_steps(runtime::runtime& host, int steps) -> std::expected<store::workflow_run, runtime::error>;

/// Waits until the run reaches @p status, reading it through @p caller.
/// @param caller A runtime of the caller's own on the same database.
/// @param run_id The run.
/// @param status The status to wait for.
/// @param timeout How long to wait.
/// @return The run in that status, or a timeout error naming the status it was in.
export [[nodiscard]] auto wait_for(runtime::runtime& caller, std::string_view run_id, store::run_status status,
                                   std::chrono::milliseconds timeout) -> std::expected<store::workflow_run, runtime::error>;

} // namespace centurion::engine::example::run_control
