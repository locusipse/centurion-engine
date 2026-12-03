/// @file
/// @brief The `long-activity` example: an activity that works for longer than its lease, kept alive by
/// heartbeats.
module;

export module centurion.engine.example.long_activity.work;

import std;
import centurion.engine.async;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::long_activity {

/// How the runtime holds activity leases.
export struct lease_settings {
  std::chrono::milliseconds lease_{std::chrono::seconds{1}}; ///< How long a claim lasts unrenewed.
  std::chrono::milliseconds heartbeat_{
      std::chrono::milliseconds{250}}; ///< How often a running attempt renews it; shorter than the lease.
};

/// Opens an in-memory runtime serving `example.work@1`, which takes `{"millis"}`, waits that long without
/// blocking its executor thread (stopping early if the run is cancelled), and returns `{"attempt"}`.
/// @param leases How the runtime holds leases.
/// @param on The executor the activity runs on; it must outlive the runtime.
/// @param attempts Counts every attempt the activity starts.
/// @return The runtime, or its error (also when the heartbeat isn't shorter than the lease).
export [[nodiscard]] auto open_runtime(lease_settings const& leases, async::executor& on,
                                       std::shared_ptr<std::atomic<int>> attempts)
    -> std::expected<runtime::runtime, runtime::error>;

/// Runs `wait.lua` with @p millis until it settles.
/// @param host The runtime from `open_runtime`.
/// @param millis How long the activity works.
/// @return The settled run, or the error.
export [[nodiscard]] auto work(runtime::runtime& host, std::chrono::milliseconds millis)
    -> std::expected<store::workflow_run, runtime::error>;

} // namespace centurion::engine::example::long_activity
