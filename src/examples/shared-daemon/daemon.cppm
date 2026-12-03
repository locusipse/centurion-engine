/// @file
/// @brief The `shared-daemon` example: one long-lived process that serves a consumer's activities over a
/// database that other processes start and control runs in.
module;

export module centurion.engine.example.shared_daemon.daemon;

import std;
import centurion.engine.async;
import centurion.engine.runtime;

namespace centurion::engine::example::shared_daemon {

/// Opens the daemon's runtime over @p database, serving `example.render@1`, which works for @p render_time
/// and returns `{"image", "rendered_by"}` with the daemon's process id.
/// @param database The shared database file.
/// @param render_time How long each render takes.
/// @param on The executor renders run on; it must outlive the runtime.
/// @return The runtime, or its error.
export [[nodiscard]] auto open_daemon(std::filesystem::path const& database, std::chrono::milliseconds render_time,
                                      async::executor& on) -> std::expected<runtime::runtime, runtime::error>;

/// Recovers, installs the `render` bundle and starts the scheduler. From here until `stop()`, runs that any
/// process writes to the database are picked up within the fallback interval (1 s), or at once when this
/// process wrote them.
/// @param daemon The runtime from `open_daemon`.
/// @return Nothing, or the error.
export [[nodiscard]] auto serve(runtime::runtime& daemon) -> std::expected<void, runtime::error>;

/// The file the daemon creates once it serves, so callers know they can start runs: `<database>.ready`.
/// @param database The shared database file.
/// @return Its path.
export [[nodiscard]] auto ready_file(std::filesystem::path const& database) -> std::filesystem::path;

} // namespace centurion::engine::example::shared_daemon
