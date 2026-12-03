/// @file
/// @brief The `start-and-forget` example: an `ingest` run that starts a `warmup` run and doesn't wait for it.
module;

export module centurion.engine.example.start_and_forget.gallery;

import std;
import centurion.engine.example.support;
import centurion.engine.runtime;

namespace centurion::engine::example::start_and_forget {

/// The activities the two bundles call:
/// - `example.ingest@1` takes `{"gallery"}` and returns `{"images": 3}` (pure);
/// - `example.start_warmup@1` takes `{"gallery"}`, starts a `warmup` run with `start_warmup`, and returns
///   `{"run": "<id>"}` (idempotent, through the request key);
/// - `example.warm@1` takes `{"gallery"}` and returns `{"thumbnails": 3}` (pure).
/// @param database The database the runtime owns, which `example.start_warmup@1` opens again.
/// @return The activities.
export [[nodiscard]] auto activities(std::filesystem::path database) -> std::vector<support::function_activity>;

/// Starts the `warmup` bundle for @p gallery, on behalf of the run @p parent_run_id. It opens its own runtime
/// over @p database, as another process would: an activity must not use its host's runtime while the
/// scheduler runs (ADR-0013). The request key is `<parent_run_id>/warmup`, so a repeat returns the same run.
/// @param database The database.
/// @param parent_run_id The run starting it.
/// @param gallery The gallery.
/// @return The warm-up run's id, or the start's error.
export [[nodiscard]] auto start_warmup(std::filesystem::path const& database, std::string_view parent_run_id,
                                       std::string_view gallery) -> std::expected<std::string, runtime::error>;

/// Installs the example's two bundles into @p host.
/// @param host The runtime.
/// @return Success, or the installation's error.
export [[nodiscard]] auto install(runtime::runtime& host) -> std::expected<void, runtime::error>;

} // namespace centurion::engine::example::start_and_forget
