// @file derive.t.cpp
// @brief Unit tests for `etcli:derive` — spec type to declaration value.
//
// The central assertion in this file is equality: a tree DERIVED from a spec
// type must be identical to the same tree written by hand with the value API.
// That is a much stronger claim than "the derived tree parses correctly", and
// it is the claim that matters, because it is what makes the derived path
// inherit everything the value path already has — consteval validation, typed
// results, the allocation-free parse — instead of merely resembling it.
//
// It is also the assertion that will catch the reflection swap going wrong.
// When `describe` starts deriving from `std::meta::members_of`, these same
// static_asserts run against reflected descriptions, and any disagreement
// between "what reflection said" and "what the author would have written"
// shows up here as a compile error rather than as a subtly wrong CLI.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// A caller's command struct, spelled the way this codebase spells structs:
// public members carry a trailing underscore, and multi-word members use
// snake_case. Both are things the derivation has to handle, because reflection
// will hand back exactly these identifiers.
struct tool_options {
  bool             verbose_{};
  std::string_view output_{};
  std::int64_t     retries_{};
  bool             dry_run_{};
};

// A member of type `std::chrono::nanoseconds` derives a `duration` option
// (SPEC-DER-3). `path` is not derivable: a path is text that says what it names,
// and `std::string_view` maps to `text`.
struct timed_options {
  std::chrono::nanoseconds wait_{};
  std::string_view         where_{};
};

} // namespace

namespace etcli {

/// @brief Description of the test's spec type.
template <>
struct describe<tool_options> {
  /// @brief Field descriptions, in declaration order.
  static constexpr std::array<field_info, 4> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_", .index_ = 1, .value_ = value_kind_of<std::string_view>()},
      {.name_ = "retries_", .index_ = 2, .value_ = value_kind_of<std::int64_t>()},
      {.name_ = "dry_run_", .index_ = 3, .value_ = value_kind_of<bool>()},
  }};
};

/// @brief Description of the duration test's spec type.
template <>
struct describe<timed_options> {
  /// @brief Field descriptions, in declaration order.
  static constexpr std::array<field_info, 2> fields{{
      {.name_ = "wait_", .index_ = 0, .value_ = value_kind_of<std::chrono::nanoseconds>()},
      {.name_ = "where_", .index_ = 1, .value_ = value_kind_of<std::string_view>(), .role_ = field_role::positional},
  }};
};

} // namespace etcli

namespace {

// The derived tree.
constexpr auto derived = etcli::cmd_from<tool_options>("tool", "Derived from a spec type");

// The same tree, written by hand with the value API. Every field here is one a
// reader could have written without knowing derivation exists — which is the
// point: if these two values are equal, the derived path has no private
// behavior of its own.
constexpr auto handwritten = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Derived from a spec type",
    .options_ = etcli::options(
        etcli::opt({.long_name_ = "--verbose", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true}),
        etcli::opt({.long_name_ = "--output", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set}),
        etcli::opt(
            {.long_name_ = "--retries", .value_ = etcli::value_kind::signed_integer, .action_ = etcli::option_action::set}),
        etcli::opt({.long_name_ = "--dry-run", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
});

static_assert(derived == handwritten, "a derived tree must be exactly a hand-written one");

// Both must also pass the same consteval validation — a derived tree is not
// exempt from the declaration rules, and nothing about derivation bypasses
// them.
static_assert(etcli::valid(derived));
static_assert(etcli::valid(handwritten));

// The typed result derives from a derived tree exactly as from a written one,
// because by the time result derivation runs there is no difference left.
static_assert(std::same_as<etcli::command_result<derived, 0>, std::tuple<bool, std::string_view, std::int64_t, bool>>);

} // namespace

namespace {

constexpr auto derived_timed = etcli::cmd_from<timed_options>("timed", "Derived with a duration");

constexpr auto handwritten_timed = etcli::cmd({
    .name_    = "timed",
    .summary_ = "Derived with a duration",
    .options_ = etcli::options(
        etcli::opt({.long_name_ = "--wait", .value_ = etcli::value_kind::duration, .action_ = etcli::option_action::set})),
    .positionals_ = etcli::positionals(etcli::pos({.name_ = "where", .value_ = etcli::value_kind::text, .required_ = false})),
});

static_assert(derived_timed == handwritten_timed, "a derived duration option must be exactly a hand-written one");
static_assert(etcli::valid(derived_timed));
static_assert(std::same_as<etcli::command_result<derived_timed, 0>, std::tuple<std::chrono::nanoseconds, std::string_view>>);

} // namespace

TEST_CASE("a std::chrono::nanoseconds member derives a duration option", "[derive][duration]") {
  static_assert(etcli::value_kind_of<std::chrono::nanoseconds>() == etcli::value_kind::duration);
  static_assert(etcli::value_kind_of<std::chrono::nanoseconds const&>() == etcli::value_kind::duration);
  static_assert(derived_timed == handwritten_timed);
  static_assert(derived_timed.nodes_[0].options_[0].value_ == etcli::value_kind::duration);
  static_assert(etcli::effective_action(derived_timed.nodes_[0].options_[0]) == etcli::option_action::set);
  // Never derived: a path, a validator and a value name are authored.
  static_assert(derived_timed.nodes_[0].options_[0].validator_ == nullptr);
  static_assert(derived_timed.nodes_[0].options_[0].value_name_.empty());
  static_assert(derived_timed.nodes_[0].positionals_[0].value_ != etcli::value_kind::path);
  static_assert(derived_timed.nodes_[0].positionals_[0].validator_ == nullptr);

  // And it parses and converts like the hand-written option.
  std::array<std::string_view, 2> const tokens{"--wait", "250ms"};
  auto const                            state = etcli::parse<derived_timed>(etcli::borrowed_arguments::from_arguments(tokens));
  REQUIRE_FALSE(state.failed());
  etcli::result_storage<derived_timed, 0> storage{};
  auto const                              result = etcli::result_from<derived_timed, 0>(state, storage);
  REQUIRE(result.has_value());
  REQUIRE(std::get<0>(*result) == std::chrono::milliseconds{250});
}

TEST_CASE("a derived tree equals the hand-written declaration", "[derive]") {
  static_assert(derived == handwritten);
  SUCCEED("compile-time only");
}

TEST_CASE("member identifiers become command-line spellings", "[derive]") {
  // Trailing underscore dropped: the house member-naming convention must not
  // leak into the CLI surface.
  static_assert(etcli::option_long_name("verbose_").view() == "--verbose");
  // Interior underscores become hyphens: written as C++ requires, spelled as a
  // command line expects.
  static_assert(etcli::option_long_name("dry_run_").view() == "--dry-run");
  // A member without the suffix is left alone.
  static_assert(etcli::option_long_name("output").view() == "--output");
  // Degenerate input must not collapse to a bare "--" (which is the argument
  // terminator, and would be a genuinely dangerous thing to derive by
  // accident). A lone underscore is not stripped — stripping needs something
  // to remain — so it survives into the name and is then hyphenated like any
  // interior underscore, yielding a name the grammar rejects. Loud, not silent.
  static_assert(etcli::option_long_name("_").view() != "--");
  static_assert(!etcli::is_long_option_name(etcli::option_long_name("_").view()));
  SUCCEED("compile-time only");
}

TEST_CASE("positional names keep underscores and drop the suffix", "[derive]") {
  // A positional's name is a usage metavariable, not something the caller
  // types, so hyphenating it would misrepresent the interface.
  static_assert(etcli::positional_name("input_file_").view() == "input_file");
  SUCCEED("compile-time only");
}

TEST_CASE("value categories follow the member's type", "[derive]") {
  static_assert(etcli::value_kind_of<bool>() == etcli::value_kind::boolean);
  static_assert(etcli::value_kind_of<std::string_view>() == etcli::value_kind::text);
  static_assert(etcli::value_kind_of<double>() == etcli::value_kind::floating);
  static_assert(etcli::value_kind_of<float>() == etcli::value_kind::floating);
  static_assert(etcli::value_kind_of<std::uint64_t>() == etcli::value_kind::unsigned_integer);
  static_assert(etcli::value_kind_of<std::int64_t>() == etcli::value_kind::signed_integer);
  static_assert(etcli::value_kind_of<int>() == etcli::value_kind::signed_integer);
  // bool is checked before the integral cases on purpose: it satisfies
  // std::unsigned_integral, so an ordering mistake here would silently turn
  // every flag into an operand-taking option.
  static_assert(etcli::value_kind_of<bool>() != etcli::value_kind::unsigned_integer);
  SUCCEED("compile-time only");
}

TEST_CASE("actions follow the value category", "[derive]") {
  // A boolean is a flag; everything else takes an operand. append and count
  // are statements about repetition that a type cannot answer, so they are not
  // derivable and stay explicit in the value API.
  static_assert(etcli::fields_of<tool_options>()[0].value_ == etcli::value_kind::boolean);
  static_assert(derived.nodes_[0].options_[0].action_ == etcli::option_action::set_true);
  static_assert(derived.nodes_[0].options_[1].action_ == etcli::option_action::set);
  SUCCEED("compile-time only");
}

namespace {

// Roles are per-field, so one spec type can produce both options and
// positionals — the realistic shape of a subcommand.
struct mixed_spec {
  bool             force_{};
  std::string_view source_{};
  std::string_view destination_{};
};

} // namespace

namespace etcli {

/// @brief A description mixing option and positional roles.
template <>
struct describe<mixed_spec> {
  /// @brief One option followed by two required positionals.
  static constexpr std::array<field_info, 3> fields{{
      {.name_ = "force_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_     = "source_",
       .index_    = 1,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
      {.name_     = "destination_",
       .index_    = 2,
       .value_    = value_kind_of<std::string_view>(),
       .role_     = field_role::positional,
       .required_ = true},
  }};
};

} // namespace etcli

namespace {

constexpr auto mixed = etcli::cmd_from<mixed_spec>("copy", "Copy a file");

static_assert(etcli::valid(mixed));
static_assert(mixed.nodes_[0].option_count_ == 1);
static_assert(mixed.nodes_[0].positional_count_ == 2);
static_assert(mixed.nodes_[0].options_[0].long_name_.view() == "--force");
static_assert(mixed.nodes_[0].positionals_[0].name_.view() == "source");
static_assert(mixed.nodes_[0].positionals_[1].name_.view() == "destination");
static_assert(mixed.nodes_[0].positionals_[0].required_);

} // namespace

TEST_CASE("one spec type can yield both options and positionals", "[derive]") {
  static_assert(mixed.nodes_[0].option_count_ == 1);
  static_assert(mixed.nodes_[0].positional_count_ == 2);
  SUCCEED("compile-time only");
}

TEST_CASE("a derived tree parses argv like any other declaration", "[derive][parse]") {
  // The end-to-end point of the bridge: nothing below :derive knows a spec
  // type was involved, so the ordinary parse path applies unchanged.
  std::array<std::string_view, 3> tokens{"--verbose", "--output=out.bin", "--retries=3"};

  auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const state     = etcli::parse<derived>(arguments);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.option_present(0, 0));
  REQUIRE(state.option_value(0, 1) == "out.bin");
  REQUIRE(state.option_value(0, 2) == "3");
  REQUIRE_FALSE(state.option_present(0, 3)); // --dry-run absent
}

TEST_CASE("a derived tree nests hand-written subcommands", "[derive]") {
  // Name and structure are arguments, not derived: a struct describes one
  // command's arguments, not what the command is called or what it nests.
  static constexpr auto nested =
      etcli::cmd_from<tool_options>("tool", "Root", etcli::subcommands(etcli::cmd_from<mixed_spec>("copy", "Copy a file")));

  static_assert(etcli::valid(nested));
  static_assert(nested.count_ == 2);
  static_assert(nested.nodes_[1].name_.view() == "copy");
  static_assert(nested.nodes_[1].parent_ == 0);
  SUCCEED("compile-time only");
}

namespace {

// Reproduction of the installed-package consumer's spec, kept here so the
// validator that rejects it is identifiable from a normal test run rather than
// only as an opaque `static_assert(valid(tree))` failure inside a throwaway
// consumer build.
struct consumer_spec {
  bool             verbose_{};
  std::string_view output_{};
  bool             dry_run_{};
};

} // namespace

namespace etcli {

/// @brief Description mirroring tests/consumer/main.cpp.
template <>
struct describe<consumer_spec> {
  /// @brief Two flags and one text option.
  static constexpr std::array<field_info, 3> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_", .index_ = 1, .value_ = value_kind_of<std::string_view>()},
      {.name_ = "dry_run_", .index_ = 2, .value_ = value_kind_of<bool>()},
  }};
};

} // namespace etcli

namespace {
constexpr auto consumer_tree = etcli::cmd_from<consumer_spec>("tool", "Consumer fixture");
} // namespace

// Capacity applies to derived trees exactly as to written ones: this summary
// is 34 characters against the default 32-character `max_text_`, so it is
// stored truncated and the tree is rejected. Deriving does not smuggle a
// declaration past a capacity bound (ADR 0002: never silent truncation).
namespace {
constexpr auto overlong_summary = etcli::cmd_from<consumer_spec>("tool", "Installed-package consumer fixture");
static_assert(etcli::overflowed(overlong_summary));
static_assert(!etcli::valid(overlong_summary));
} // namespace

TEST_CASE("an over-long summary is rejected in a derived tree too", "[derive][validation]") {
  static_assert(!etcli::valid(overlong_summary));
  SUCCEED("compile-time only");
}

TEST_CASE("the consumer fixture's derived tree passes every validator", "[derive][validation]") {
  static_assert(!etcli::overflowed(consumer_tree));
  static_assert(etcli::valid_names(consumer_tree));
  static_assert(etcli::unique_long_option_names(consumer_tree));
  static_assert(etcli::unique_path_option_names(consumer_tree));
  static_assert(etcli::unique_command_names(consumer_tree));
  static_assert(etcli::coherent_visibility(consumer_tree));
  static_assert(etcli::ordered_positionals(consumer_tree));
  static_assert(etcli::coherent_actions(consumer_tree));
  static_assert(etcli::coherent_defaults(consumer_tree));
  static_assert(etcli::valid_constraints(consumer_tree));
  static_assert(etcli::coherent_completion(consumer_tree));
  static_assert(etcli::valid_completion_providers(consumer_tree));
  static_assert(etcli::distinct_generated_names(consumer_tree));
  SUCCEED("compile-time only");
}
