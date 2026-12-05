/// @file
/// @brief The `retry-backoff` example's activities, for `sync.lua` (ADR-0020).
module;

export module centurion.engine.example.retry_backoff.mirror;

import std;
import centurion.engine.example.support;

namespace centurion::engine::example::retry_backoff {

/// The two activities `sync.lua` calls:
/// - `example.fetch@1` takes `{"source", "flaky"}`. A source named `missing` fails with `not_found`; otherwise its
///   first `flaky` attempts fail with `unavailable`. Both say `"retryable": true`, so the call's policy decides.
///   Then it returns `{"bytes", "attempt"}` (idempotent).
/// - `example.mirror@1` takes `{"bytes", "slow"}` and returns `{"mirrored"}`; when `slow`, it waits up to ten
///   seconds, or until it is told to stop (idempotent).
/// @param fetches Counts the attempts `example.fetch@1` served; it must outlive the registry.
/// @return The activities.
export [[nodiscard]] auto activities(std::shared_ptr<std::atomic<int>> fetches) -> std::vector<support::function_activity>;

/// Where `sync.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

} // namespace centurion::engine::example::retry_backoff
