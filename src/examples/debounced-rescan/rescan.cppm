/// @file
/// @brief The `debounced-rescan` example's activity and signal sender, for `rescan.lua` (ADR-0022).
module;

export module centurion.engine.example.debounced_rescan.rescan;

import std;
import centurion.engine.example.support;
import centurion.engine.runtime;

namespace centurion::engine::example::debounced_rescan {

/// The scans that ran, in order: each is the photos one burst brought, shared with the activity.
export struct scan_log {
  std::mutex                    mutex_; ///< Guards `scans_`.
  std::vector<std::vector<int>> scans_; ///< Each scan's photos, in the order they arrived.
};

/// The activity `rescan.lua` calls: `example.scan@1` takes `{"burst", "photos"}`, records the photos in @p log
/// and returns `{"scanned"}`, how many it scanned (idempotent).
/// @param log Where the scans are recorded; it must outlive the registry.
/// @return The activity.
export [[nodiscard]] auto activities(std::shared_ptr<scan_log> log) -> std::vector<support::function_activity>;

/// Sends one `photos.added` signal per photo to @p run_id, as `local`, each under its own idempotency key
/// (`photo-<n>`), as a webhook that retries would.
/// @param host The runtime.
/// @param run_id The run.
/// @param photos The photos, in order.
/// @return How many of the sends a waiting receive took at once, or the first failure.
export [[nodiscard]] auto send_photos(runtime::runtime& host, std::string_view run_id, std::span<int const> photos)
    -> std::expected<std::size_t, runtime::error>;

/// Where `rescan.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

} // namespace centurion::engine::example::debounced_rescan
