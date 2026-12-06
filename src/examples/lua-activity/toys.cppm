/// @file
/// @brief The `lua-activity` example's two toy capabilities and its Lua activity (ADR-0030 §4, ADR-0031).
module;

export module centurion.engine.example.lua_activity.toys;

import std;
import centurion.engine.capability;
import centurion.engine.extension;
import centurion.engine.store;

namespace centurion::engine::example::lua_activity {

/// How often each capability was really called; a reused call isn't counted.
export struct counters {
  std::atomic_int clock{}; ///< `clock.now` calls.
  std::atomic_int kv{};    ///< `kv.get` calls.
};

/// The two toy capabilities:
/// - `clock.now` (run again): a fake clock, `{"ms": 1000 * k}` for its k-th call.
/// - `kv.get` (run again): `{"value": …}` for a key of a fixed album table, `not_found` for another. The grant's
///   limits `{"prefix": …}` bound the keys it reads. When @p busy_once, its second call fails with `busy`, retryable.
/// @param seen Counts the calls; it must outlive the capabilities.
/// @param busy_once Whether `kv.get` fails once.
/// @return The capabilities.
export [[nodiscard]] auto capabilities(std::shared_ptr<counters> seen, bool busy_once)
    -> std::vector<std::shared_ptr<capability::capability>>;

/// Registers `example.label@1`, the Lua activity in `label.lua`, with its module `format.lua`.
/// @param registry The registry the runtime opens over.
/// @return Success, or the registry's refusal.
export [[nodiscard]] auto register_label(extension::registry& registry) -> std::expected<void, extension::error>;

/// The grants a run needs: the clock, and `kv.get` limited to album keys.
/// @return The grants.
export [[nodiscard]] auto grants() -> std::vector<store::capability_grant>;

/// Where `photos.lua` is.
/// @return The path, in the example's source directory.
export [[nodiscard]] auto workflow_file() -> std::filesystem::path;

} // namespace centurion::engine::example::lua_activity
