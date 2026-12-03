/// @file
/// @brief The `chunked-checkpoint` example: one activity works through chunks, checkpointing after each, and
/// a new attempt after a crash resumes from the last checkpoint.
module;

export module centurion.engine.example.chunked_checkpoint.chunks;

import std;
import centurion.engine.async;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::chunked_checkpoint {

/// Where the example keeps its state.
export struct settings {
  std::filesystem::path database_{}; ///< The engine's database.
  std::filesystem::path work_log_{}; ///< One line per chunk processed: `chunk <n> attempt <ordinal>`.
  std::uint64_t         chunks_{5};  ///< How many chunks the run processes.
};

/// Opens a runtime over the example's database that serves `example.process_chunks@1`, with a 1 s lease so
/// a crashed attempt is noticed quickly.
/// @param with The example's state.
/// @param on The executor the activity runs on; it must outlive the runtime.
/// @return The runtime, or its error.
export [[nodiscard]] auto open_runtime(settings const& with, async::executor& on)
    -> std::expected<runtime::runtime, runtime::error>;

/// Recovers, installs the bundle, starts the run (or finds the one a previous process started: the request
/// key is fixed), and runs the engine until it settles.
/// @param host The runtime from `open_runtime`.
/// @param with The example's state.
/// @return The settled run, or the error.
export [[nodiscard]] auto process(runtime::runtime& host, settings const& with)
    -> std::expected<store::workflow_run, runtime::error>;

} // namespace centurion::engine::example::chunked_checkpoint
