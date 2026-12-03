/// @file
/// @brief The `capacity-lanes` example: activity types with their own concurrency limits, shared by every
/// run.
module;

export module centurion.engine.example.capacity_lanes.lanes;

import std;
import centurion.engine.async;
import centurion.engine.runtime;

namespace centurion::engine::example::capacity_lanes {

/// One lane: an activity type, its concurrency limit, and what it saw.
export struct lane {
  std::string               name_;        ///< The type is `example.<name>@1`.
  std::size_t               limit_{1};    ///< `max_concurrent_attempts_`: attempts at once, across all runs.
  std::chrono::milliseconds work_time_{}; ///< How long each attempt works.
  std::size_t               jobs_{};      ///< How many runs use this lane.
};

/// What a lane's attempts did.
export struct lane_report {
  std::string               name_;             ///< The lane.
  std::size_t               limit_{};          ///< Its limit.
  std::size_t               peak_{};           ///< The most attempts that ran at once.
  std::size_t               done_{};           ///< Attempts that finished.
  std::chrono::milliseconds finished_after_{}; ///< From starting the scheduler until its last attempt finished.
};

/// What one call of `run_lanes` saw.
export struct report {
  std::vector<lane_report>  lanes_;       ///< Per lane, in the order given.
  std::size_t               completed_{}; ///< Runs that completed.
  std::chrono::milliseconds elapsed_{};   ///< From starting the scheduler until every run settled.
};

/// Starts @p lanes' jobs as runs of `job.lua` in an in-memory runtime, runs the scheduler until all of them
/// settle, and reports how many attempts each lane ran at once.
/// @param lanes The lanes.
/// @param process_limit Activities the process runs at once, over every lane (`scheduler::limits`; the
/// engine's default is 4).
/// @return The report, or the error.
export [[nodiscard]] auto run_lanes(std::vector<lane> const& lanes, std::size_t process_limit)
    -> std::expected<report, runtime::error>;

} // namespace centurion::engine::example::capacity_lanes
