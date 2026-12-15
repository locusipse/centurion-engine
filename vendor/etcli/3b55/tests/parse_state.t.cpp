#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// A representative nested tree covering the whole Milestone-2 grammar surface,
// authored root-to-leaf so the pre-order indices the parse_state reports are
// fixed here:
//
//   tool (pre-order index 0)
//     options: 0 --config/-c set text   (inherited by children)
//     copy (pre-order index 1)
//       options: 0 --force/-f  set_true  (local flag)
//                1 --output/-o set text  (local value)
//                2 --include/-I append   (local, repeatable value)
//       positionals: 0 source (required, max 1)
//                    1 extra  (optional, max 3 — variadic tail)
//
// The root declares a subcommand and no positionals, so a bare word at the root
// is an unrecognized subcommand (unknown_command); `copy` is a leaf with no
// children, so a surplus word there is a too-many positional instead.
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Parse-state fixture",
    .options_     = etcli::options(etcli::opt(
        {.long_name_ = "--config", .short_name_ = 'c', .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "copy",
        .summary_     = "Copy files",
        .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                   .short_name_ = 'f',
                                                   .value_      = etcli::value_kind::boolean,
                                                   .action_     = etcli::option_action::set_true}),
                                       etcli::opt({.long_name_  = "--output",
                                                   .short_name_ = 'o',
                                                   .value_      = etcli::value_kind::text,
                                                   .action_     = etcli::option_action::set}),
                                       etcli::opt({.long_name_  = "--include",
                                                   .short_name_ = 'I',
                                                   .value_      = etcli::value_kind::text,
                                                   .action_     = etcli::option_action::append})),
        .positionals_ = etcli::positionals(
            etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
    })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index = 0;
constexpr std::size_t copy_index = 1;

// Parse a caller-owned token span in constant evaluation through the span entry
// point. A template Max lets a test provoke option-store overflow with a small
// bound while keeping the positional store at its default.
template <auto Tree, std::size_t MaxOptions = etcli::default_max_occurrences>
consteval auto run(std::span<std::string_view const> tokens) {
  auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
  return etcli::parse<Tree, etcli::default_path_depth, MaxOptions>(arguments);
}

} // namespace

TEST_CASE("a full successful parse composes command, options, and positionals", "[parse-state][happy]") {
  // Select copy, use the inherited --config and local -f, a repeated append -I,
  // then a required positional and a two-token variadic tail.
  std::array<std::string_view, 11> full{"copy", "--config", "cfg.ini", "-f", "-I", "a.h", "-I", "b.h", "src.txt", "e1", "e2"};

  auto const arguments = etcli::borrowed_arguments::from_arguments(full);
  auto const state     = etcli::parse<tree>(arguments);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::none);

  // Matched command and canonical path.
  REQUIRE(state.command_index() == copy_index);
  REQUIRE(state.path().leaf().view() == "copy");
  REQUIRE(state.path().size() == 2);

  // Presence keyed by declaration: --config is inherited (declared on the root),
  // -f is local, --include is local and repeated twice.
  REQUIRE(state.option_present(root_index, 0)); // inherited --config
  REQUIRE(state.option_value(root_index, 0) == "cfg.ini");
  REQUIRE(state.option_present(copy_index, 0));    // -f
  REQUIRE(state.option_count(copy_index, 2) == 2); // repeated -I
  REQUIRE(state.option_value(copy_index, 2, 0) == "a.h");
  REQUIRE(state.option_value(copy_index, 2, 1) == "b.h");
  REQUIRE_FALSE(state.option_present(copy_index, 1)); // --output absent

  // Positional presence and the variadic tail.
  REQUIRE(state.positional_present(0));
  REQUIRE(state.positional_value(0) == "src.txt");
  REQUIRE(state.positional_count(1) == 2); // e1, e2 into the variadic slot
  REQUIRE(state.positional_value(1, 0) == "e1");
  REQUIRE(state.positional_value(1, 1) == "e2");
}

TEST_CASE("argc/argv and span entry points yield the same parse state", "[parse-state][happy][input]") {
  char const*                     raw[] = {"tool", "copy", "--config", "cfg.ini", "-f", "src.txt"};
  std::array<std::string_view, 5> span_tokens{"copy", "--config", "cfg.ini", "-f", "src.txt"};

  auto const process_arguments = etcli::borrowed_arguments::from_process(6, raw);
  auto const span_arguments    = etcli::borrowed_arguments::from_arguments(span_tokens);

  auto const from_process = etcli::parse<tree>(process_arguments);
  auto const from_span    = etcli::parse<tree>(span_arguments);

  REQUIRE(from_process == from_span);
  REQUIRE(from_process.command_index() == copy_index);
  REQUIRE(from_process.option_present(root_index, 0));
  REQUIRE(from_process.positional_value(0) == "src.txt");
}

TEST_CASE("a bare word in command position is an unknown command", "[parse-state][error]") {
  std::array<std::string_view, 1> tokens{"bogus"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<tree>(arguments);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::unknown_command);
  REQUIRE(state.error().token() == "bogus");
  REQUIRE(state.command_index() == root_index); // stopped at the root
}

TEST_CASE("an option error is the first error and stops the parse", "[parse-state][error]") {
  SECTION("unknown long option") {
    std::array<std::string_view, 3> tokens{"copy", "--nope", "src.txt"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
    REQUIRE(state.error().token() == "--nope");
  }
  SECTION("unknown short option") {
    std::array<std::string_view, 2> tokens{"copy", "-x"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unknown_short_option);
    REQUIRE(state.error().short_name() == 'x');
  }
  SECTION("missing option value") {
    std::array<std::string_view, 2> tokens{"copy", "--config"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::missing_option_value);
  }
  SECTION("unexpected option value") {
    std::array<std::string_view, 2> tokens{"copy", "--force=on"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::unexpected_option_value);
  }
}

TEST_CASE("an option error wins over a later positional error", "[parse-state][error][precedence]") {
  // `--nope` is an unknown option and `x`/`y`/`z`/`w`/`v` would overflow the
  // positionals, but the option error is earlier in the stream and is retained.
  std::array<std::string_view, 7> tokens{"copy", "--nope", "x", "y", "z", "w", "v"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<tree>(arguments);
  REQUIRE(state.error().category() == etcli::parse_error_category::unknown_long_option);
}

TEST_CASE("positional errors are surfaced when options succeed", "[parse-state][error]") {
  SECTION("missing required positional") {
    std::array<std::string_view, 2> tokens{"copy", "-f"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::missing_required_positional);
    REQUIRE(state.error().positional_index() == 0); // source
  }
  SECTION("too many positionals") {
    // source (1) + extra (max 3) = 4 slots; a fifth token is unexpected.
    std::array<std::string_view, 6> tokens{"copy", "a", "b", "c", "d", "e"};
    auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
    auto const                      state     = etcli::parse<tree>(arguments);
    REQUIRE(state.error().category() == etcli::parse_error_category::too_many_positionals);
    REQUIRE(state.error().token() == "e");
  }
}

TEST_CASE("the double-dash terminator makes the tail positional", "[parse-state][terminator]") {
  // After `--`, an option-shaped token is an ordinary positional value.
  std::array<std::string_view, 4> tokens{"copy", "--", "--weird", "src.txt"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<tree>(arguments);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.terminated());
  REQUIRE(state.positional_value(0) == "--weird");    // source slot
  REQUIRE(state.positional_value(1, 0) == "src.txt"); // variadic slot
}

TEST_CASE("occurrence overflow maps to capacity_exceeded", "[parse-state][capacity]") {
  // A two-slot option store overflows on the third recorded occurrence.
  std::array<std::string_view, 7> tokens{"copy", "-I", "a", "-I", "b", "-I", "c"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<tree, etcli::default_path_depth, 2>(arguments);

  REQUIRE(state.failed());
  REQUIRE(state.error().category() == etcli::parse_error_category::capacity_exceeded);
}

TEST_CASE("both Q804 capacity tiers parse identically", "[parse-state][capacity][tiers]") {
  std::array<std::string_view, 5> tokens{"copy", "--config", "cfg.ini", "src.txt", "e1"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);

  // Simple tier: every bound defaulted.
  auto const simple = etcli::parse<tree>(arguments);
  // Advanced tier: explicit MaxDepth, option, and positional bounds.
  auto const advanced = etcli::parse<tree, 4, 8, 4>(arguments);

  REQUIRE_FALSE(simple.failed());
  REQUIRE_FALSE(advanced.failed());
  REQUIRE(simple.command_index() == advanced.command_index());
  REQUIRE(simple.option_value(root_index, 0) == advanced.option_value(root_index, 0));
  REQUIRE(simple.positional_value(0) == advanced.positional_value(0));
  REQUIRE(simple.positional_value(1, 0) == advanced.positional_value(1, 0));
}

TEST_CASE("a compose runs in constant evaluation", "[parse-state][constexpr]") {
  // The whole compose is constexpr; assert a representative success and failure at
  // compile time so the value-only, allocation-free contract is machine-checked.
  static constexpr std::array<std::string_view, 3> good{"copy", "-f", "src.txt"};
  static constexpr std::array<std::string_view, 2> bad{"copy", "--nope"};

  static_assert(!run<tree>(good).failed());
  static_assert(run<tree>(good).command_index() == copy_index);
  static_assert(run<tree>(good).positional_value(0) == "src.txt");
  static_assert(run<tree>(bad).error().category() == etcli::parse_error_category::unknown_long_option);

  SUCCEED();
}
