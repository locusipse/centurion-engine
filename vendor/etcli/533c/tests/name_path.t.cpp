#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// Fixed-capacity string
// ---------------------------------------------------------------------------

constexpr etcli::fixed_string<8> short_name{"run"};
constexpr etcli::fixed_string<>  default_name{"deploy"};

static_assert(short_name.capacity() == 8);
static_assert(short_name.size() == 3);
static_assert(!short_name.empty());
static_assert(!short_name.overflowed());
static_assert(short_name.view() == "run");
static_assert(short_name[0] == 'r');
static_assert(default_name.capacity() == etcli::default_name_capacity);

// Same contents in the same-capacity type compare equal; padding stays zeroed.
static_assert(etcli::fixed_string<8>{"run"} == etcli::fixed_string<8>{"run"});
static_assert(!(etcli::fixed_string<8>{"run"} == etcli::fixed_string<8>{"walk"}));

// Overflow is flagged, not silently accepted: a source longer than the capacity
// records the condition and truncates to the capacity rather than corrupting
// adjacent storage.
constexpr etcli::fixed_string<4> overflowing{"toolongname"};
static_assert(overflowing.overflowed());
static_assert(overflowing.size() == 4);
static_assert(overflowing.view() == "tool");

// Exact-capacity fit is not an overflow (boundary case).
constexpr etcli::fixed_string<4> exact{"list"};
static_assert(!exact.overflowed());
static_assert(exact.size() == 4);

// ---------------------------------------------------------------------------
// Name grammar
// ---------------------------------------------------------------------------

// Commands and positionals accept identifiers.
static_assert(etcli::is_command_name(std::string_view{"run"}));
static_assert(etcli::is_command_name(std::string_view{"build-all"}));
static_assert(etcli::is_command_name(std::string_view{"a1_b2"}));
static_assert(etcli::is_positional_name(std::string_view{"target"}));

// Commands and positionals reject non-identifiers.
static_assert(!etcli::is_command_name(std::string_view{""}));
static_assert(!etcli::is_command_name(std::string_view{"1st"}));  // leading digit
static_assert(!etcli::is_command_name(std::string_view{"-run"})); // leading hyphen
static_assert(!etcli::is_command_name(std::string_view{"has space"}));
static_assert(!etcli::is_command_name(std::string_view{"bang!"}));
static_assert(!etcli::is_positional_name(std::string_view{"--flag"}));

// Embedded NUL is rejected because it is not an identifier byte.
static_assert(!etcli::is_command_name(std::string_view{"ab\0cd", 5}));

// Long options require the "--" prefix and an identifier remainder.
static_assert(etcli::is_long_option_name(std::string_view{"--verbose"}));
static_assert(etcli::is_long_option_name(std::string_view{"--no-color"}));
static_assert(!etcli::is_long_option_name(std::string_view{"verbose"})); // missing prefix
static_assert(!etcli::is_long_option_name(std::string_view{"--"}));      // empty remainder
static_assert(!etcli::is_long_option_name(std::string_view{"-v"}));      // single dash
static_assert(!etcli::is_long_option_name(std::string_view{"---x"}));    // remainder starts '-'

// Short options are a single ASCII letter.
static_assert(etcli::is_short_option_name('v'));
static_assert(etcli::is_short_option_name('Z'));
static_assert(!etcli::is_short_option_name('1'));
static_assert(!etcli::is_short_option_name('-'));
static_assert(!etcli::is_short_option_name('\0'));

// The stored-string overloads also reject an overflowed name even when its
// truncated contents would otherwise be well formed.
constexpr etcli::fixed_string<4> valid_stored{"run"};
constexpr etcli::fixed_string<4> overflow_stored{"runner"};
static_assert(etcli::is_command_name(valid_stored));
static_assert(!etcli::is_command_name(overflow_stored));
static_assert(overflow_stored.view() == "runn"); // truncated remainder is a valid identifier
static_assert(etcli::is_command_name(overflow_stored.view()));

// ---------------------------------------------------------------------------
// Canonical path representation
//
// Pre-order layout of:  tool -> { config -> set }, run
//   index 0: tool   (parent npos, root)
//   index 1: config (parent 0)
//   index 2: set    (parent 1)
//   index 3: run    (parent 0)
// ---------------------------------------------------------------------------

constexpr std::array<etcli::path_node<>, 4> layout{{
    {.name_ = "tool", .parent_ = etcli::npos},
    {.name_ = "config", .parent_ = 0},
    {.name_ = "set", .parent_ = 1},
    {.name_ = "run", .parent_ = 0},
}};

static_assert(etcli::depth_of(layout, 0) == 0);
static_assert(etcli::depth_of(layout, 1) == 1);
static_assert(etcli::depth_of(layout, 2) == 2);
static_assert(etcli::depth_of(layout, 3) == 1);

constexpr auto root_path = etcli::derive_path(layout, 0);
static_assert(root_path.size() == 1);
static_assert(root_path[0].view() == "tool");
static_assert(root_path.leaf().view() == "tool");

constexpr auto nested_path = etcli::derive_path(layout, 2);
static_assert(nested_path.size() == 3);
static_assert(nested_path[0].view() == "tool");
static_assert(nested_path[1].view() == "config");
static_assert(nested_path[2].view() == "set");
static_assert(nested_path.leaf().view() == "set");
static_assert(!nested_path.overflowed());

constexpr auto sibling_path = etcli::derive_path(layout, 3);
static_assert(sibling_path.size() == 2);
static_assert(sibling_path[0].view() == "tool");
static_assert(sibling_path[1].view() == "run");

// A node whose derived depth exceeds the requested MaxDepth is flagged, not
// truncated: the path is marked overflowed and left empty.
constexpr auto shallow_path = etcli::derive_path<2>(layout, 2);
static_assert(shallow_path.overflowed());
static_assert(shallow_path.empty());

// An npos index yields an empty path with no ancestors.
constexpr auto empty_path = etcli::derive_path(layout, etcli::npos);
static_assert(empty_path.empty());
static_assert(!empty_path.overflowed());

} // namespace

TEST_CASE("fixed_string stores bounded contents and flags overflow", "[name][fixed_string]") {
  STATIC_REQUIRE(short_name.view() == "run");
  STATIC_REQUIRE(overflowing.overflowed());
  REQUIRE(short_name.size() == 3);
  REQUIRE(overflowing.view() == "tool");
}

TEST_CASE("the name grammar accepts valid and rejects invalid names", "[name][grammar]") {
  REQUIRE(etcli::is_command_name(std::string_view{"run"}));
  REQUIRE_FALSE(etcli::is_command_name(std::string_view{"1st"}));
  REQUIRE(etcli::is_long_option_name(std::string_view{"--verbose"}));
  REQUIRE_FALSE(etcli::is_long_option_name(std::string_view{"verbose"}));
  REQUIRE(etcli::is_short_option_name('v'));
  REQUIRE_FALSE(etcli::is_short_option_name('-'));
  REQUIRE_FALSE(etcli::is_command_name(overflow_stored));
}

TEST_CASE("canonical paths derive from a pre-order parent layout", "[name][path]") {
  STATIC_REQUIRE(nested_path.size() == 3);
  REQUIRE(nested_path[0].view() == "tool");
  REQUIRE(nested_path[1].view() == "config");
  REQUIRE(nested_path.leaf().view() == "set");
  REQUIRE(etcli::depth_of(layout, 2) == 2);
}

TEST_CASE("path derivation flags depth overflow without truncating", "[name][path]") {
  STATIC_REQUIRE(shallow_path.overflowed());
  REQUIRE(shallow_path.empty());
}
