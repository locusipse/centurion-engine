/// @file
/// @brief The `paced-steps` example's activity, for `startup.lua` (ADR-0021).
module;

export module centurion.engine.example.paced_steps.steps;

import std;
import centurion.engine.example.support;

namespace centurion::engine::example::paced_steps {

/// When each step ran, in the order the steps ran, shared with the activity.
export struct step_log {
  std::mutex                                                                 mutex_;   ///< Guards `entries_`.
  std::vector<std::pair<std::string, std::chrono::steady_clock::time_point>> entries_; ///< Step name and when it ran.
};

/// The activity `startup.lua` calls: `example.step@1` takes `{"step"}`, records the step in @p log and returns
/// `{"step"}` (idempotent).
/// @param log Where the steps are recorded; it must outlive the registry.
/// @return The activity.
export [[nodiscard]] auto activities(std::shared_ptr<step_log> log) -> std::vector<support::function_activity>;

/// Where `startup.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

} // namespace centurion::engine::example::paced_steps
