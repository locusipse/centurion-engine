/// @file
/// @brief The `at-most-once` example: a send that is never repeated, with effect evidence that lets recovery
/// tell "not sent", "sent" and "can't tell" apart after a crash.
module;

export module centurion.engine.example.at_most_once.notify;

import std;
import centurion.engine.async;
import centurion.engine.runtime;

namespace centurion::engine::example::at_most_once {

/// Where the example keeps its state.
export struct settings {
  std::filesystem::path     database_{};                     ///< The engine's database.
  std::filesystem::path     outbox_{};                       ///< The "notification service": one line per message sent.
  std::chrono::milliseconds wait_{std::chrono::seconds{10}}; ///< How long to wait for the run to settle.
};

/// How a call of `notify` ended.
export enum class outcome {
  completed, ///< The run completed: the message was sent once.
  parked,    ///< The send's outcome is unknown, so the engine parked it for reconciliation; it won't resend.
};

/// What `notify` found.
export struct report {
  outcome     outcome_{}; ///< How it ended.
  std::string detail_{};  ///< The run's result when completed; the parked activity's id when parked.
};

/// Opens a runtime over the example's database that serves `example.send@1` (effect `at_most_once`), with a
/// 1 s lease so a crashed attempt is noticed quickly.
/// @param with The example's state.
/// @param on The executor the activity runs on; it must outlive the runtime.
/// @return The runtime, or its error.
export [[nodiscard]] auto open_runtime(settings const& with, async::executor& on)
    -> std::expected<runtime::runtime, runtime::error>;

/// Recovers, installs the bundle, starts the run (or finds the one a crashed process started: the request
/// key is fixed), and waits for it to settle or for its send to be parked.
/// @param host The runtime from `open_runtime`.
/// @param with The example's state.
/// @return What happened, or the error.
export [[nodiscard]] auto notify(runtime::runtime& host, settings const& with) -> std::expected<report, runtime::error>;

} // namespace centurion::engine::example::at_most_once
