/// @file etcli-version.cppm
/// @brief `etcli:version` — build identity.
///
/// Deliberately trivial and deliberately first: it is the smallest export
/// that proves the whole module toolchain (interface unit -> BMI -> static
/// library -> installed FILE_SET -> consumer `import etcli;`) is wired
/// correctly. When a toolchain bump breaks the module plumbing, this is the
/// test that fails first and most legibly.

export module etcli:version;

import std;

namespace etcli {

/// @brief The library's version, as a `MAJOR.MINOR.PATCH` string.
/// @return A view over static storage; valid for the program's lifetime.
///
/// Kept in sync by hand with the `project(etcli VERSION ...)` declaration in
/// the top-level CMakeLists.txt; tests/version.t.cpp asserts the shape, and
/// the shape assertion is what catches a half-finished bump.
export [[nodiscard]] consteval auto version() noexcept -> std::string_view {
  return "0.1.0";
}

} // namespace etcli
