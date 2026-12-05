/// @file
/// @brief The `fan-out` example: a `scan` run that fans out one owned `gallery` child per gallery (ADR-0015).
module;

export module centurion.engine.example.fan_out.scan;

import std;
import centurion.engine.runtime;
import centurion.engine.store;

namespace centurion::engine::example::fan_out {

/// Installs the example's three bundles (`scan`, `gallery`, `warmup`) into @p host.
/// @param host The runtime.
/// @return Success, or the installation's error.
export [[nodiscard]] auto install(runtime::runtime& host) -> std::expected<void, runtime::error>;

/// Starts a `scan` of @p galleries as the principal `local`.
/// @param host The runtime; its scheduler must not be running (ADR-0013).
/// @param galleries The gallery names, in start order. A name starting with `broken` fails its child.
/// @param concurrency At most this many galleries are ingested at once, 1 to 256.
/// @param on_failure `collect_all` or `fail_fast`.
/// @return The scan run, or the start's error.
export [[nodiscard]] auto start_scan(runtime::runtime& host, std::vector<std::string> const& galleries, int concurrency,
                                     std::string_view on_failure) -> std::expected<store::workflow_run, runtime::error>;

} // namespace centurion::engine::example::fan_out
