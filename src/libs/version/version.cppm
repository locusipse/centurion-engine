/// @file
/// @brief The engine's release version, for diagnostics and the CLI.
module;

#if !defined(CENTURION_ENGINE_VERSION_MAJOR) || !defined(CENTURION_ENGINE_VERSION_MINOR) ||                                      \
    !defined(CENTURION_ENGINE_VERSION_PATCH)
#error "the build must define CENTURION_ENGINE_VERSION_{MAJOR,MINOR,PATCH}"
#endif

export module centurion.engine.version;

import std;

namespace centurion::engine::version {

/// A semantic version of the engine library.
export struct release {
  /// Incremented for incompatible public API or contract changes.
  std::uint32_t major;
  /// Incremented for backward-compatible additions.
  std::uint32_t minor;
  /// Incremented for backward-compatible fixes.
  std::uint32_t patch;

  /// Orders versions by major, then minor, then patch.
  friend constexpr auto operator<=>(const release&, const release&) = default;
};

/// The version of the engine this binary was built from. It comes from the
/// `project(VERSION)` in the top-level `CMakeLists.txt`, which is its only
/// source.
export constexpr release current{
    .major = CENTURION_ENGINE_VERSION_MAJOR,
    .minor = CENTURION_ENGINE_VERSION_MINOR,
    .patch = CENTURION_ENGINE_VERSION_PATCH,
};

/// Formats @p value as `major.minor.patch`.
/// @param value The version to format.
/// @return The dotted version string.
export [[nodiscard]] auto to_string(const release& value) -> std::string {
  return std::format("{}.{}.{}", value.major, value.minor, value.patch);
}

} // namespace centurion::engine::version
