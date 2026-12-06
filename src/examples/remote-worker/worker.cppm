/// @file
/// @brief The `remote-worker` example: a process that serves `example.measure@1` to a daemon over its socket, with only
/// the engine's client, never its runtime or its database.
export module centurion.engine.example.remote_worker.worker;

import std;

namespace centurion::engine::example::remote_worker {

/// The contract this worker serves.
export inline constexpr std::string_view contract = "example.measure@1";

/// Splits an input's `text` into the words the worker counts, one step each.
/// @param input_json The input, `{"text", "pause_ms"}`.
/// @return The words, or empty when the input isn't one.
export [[nodiscard]] auto words_of(std::string_view input_json) -> std::optional<std::vector<std::string>>;

/// Serves `example.measure@1` on @p socket until @p stop is set, claiming one attempt at a time.
/// @param socket The daemon's socket.
/// @param stop Set to stop; an attempt in progress is given up, and the daemon retries it.
/// @param log Where to report what it does.
/// @return 0 after a stop, 1 when the daemon can't be reached or refuses the worker.
export auto serve(std::filesystem::path const& socket, std::atomic_bool const& stop, std::ostream& log) -> int;

} // namespace centurion::engine::example::remote_worker
