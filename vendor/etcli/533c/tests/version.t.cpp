// @file version.t.cpp
// @brief Unit tests for `etcli:version` — the toolchain canary.
//
// If the module plumbing (interface unit -> BMI -> static library ->
// `import etcli;`) is broken by a toolchain bump, this file stops compiling
// before anything more interesting does, which is the whole reason it exists
// this early.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

TEST_CASE("version is a non-empty MAJOR.MINOR.PATCH string", "[version]") {
  constexpr std::string_view v = etcli::version();
  static_assert(!v.empty());

  // Shape, not value: asserting the exact string here would make every
  // version bump a two-file edit and would not catch the mistake that
  // actually happens, which is a half-finished bump leaving a malformed
  // string behind.
  constexpr auto first_dot = v.find('.');
  static_assert(first_dot != std::string_view::npos);
  constexpr auto second_dot = v.find('.', first_dot + 1);
  static_assert(second_dot != std::string_view::npos);

  constexpr auto is_digits = [](std::string_view s) {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
  };
  static_assert(is_digits(v.substr(0, first_dot)));
  static_assert(is_digits(v.substr(first_dot + 1, second_dot - first_dot - 1)));
  static_assert(is_digits(v.substr(second_dot + 1)));
  SUCCEED("compile-time only");
}
