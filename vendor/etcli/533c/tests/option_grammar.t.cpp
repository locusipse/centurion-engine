#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// A representative single command whose local options exercise every token form
// the grammar recognizes. Authored root-to-leaf; the option order fixes the
// local option indices the occurrences report:
//
//   index 0: --verbose / -v   set_true  (flag)
//   index 1: --output  / -o   set text  (value), alias --out
//   index 2: --force   / -f   set_true  (flag)
//   index 3: --include / -I   append text (value)
//   index 4: --debug   / -d   set_true  (flag)
//   index 5: --level   / -n   count     (flag, repeatable)
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Option-grammar fixture",
    .options_ = etcli::options(etcli::opt({.long_name_  = "--verbose",
                                           .short_name_ = 'v',
                                           .value_      = etcli::value_kind::boolean,
                                           .action_     = etcli::option_action::set_true}),
                               etcli::opt({.long_name_  = "--output",
                                           .short_name_ = 'o',
                                           .value_      = etcli::value_kind::text,
                                           .action_     = etcli::option_action::set,
                                           .aliases_    = etcli::option_aliases("--out")}),
                               etcli::opt({.long_name_  = "--force",
                                           .short_name_ = 'f',
                                           .value_      = etcli::value_kind::boolean,
                                           .action_     = etcli::option_action::set_true}),
                               etcli::opt({.long_name_  = "--include",
                                           .short_name_ = 'I',
                                           .value_      = etcli::value_kind::text,
                                           .action_     = etcli::option_action::append}),
                               etcli::opt({.long_name_  = "--debug",
                                           .short_name_ = 'd',
                                           .value_      = etcli::value_kind::boolean,
                                           .action_     = etcli::option_action::set_true}),
                               etcli::opt({.long_name_  = "--level",
                                           .short_name_ = 'n',
                                           .value_      = etcli::value_kind::boolean,
                                           .action_     = etcli::option_action::count})),
});

static_assert(etcli::valid(tree));

// Run option parsing over a caller-owned token span in constant evaluation,
// returning the parse plus the cursor's final position so a single helper can
// assert both the occurrences and where the cursor was left.
template <auto Tree, std::size_t Max = etcli::default_max_occurrences>
consteval auto run(std::span<std::string_view const> tokens) {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             parsed = etcli::parse_options<Tree, Max>(0, cursor);
  struct probe {
    decltype(parsed) parse_;
    std::size_t      cursor_index_;
    std::size_t      cursor_remaining_;
  };
  return probe{parsed, cursor.index(), cursor.remaining()};
}

// --- The value/flag grammar predicate ---------------------------------------
static_assert(etcli::option_takes_value(etcli::option_action::set));
static_assert(etcli::option_takes_value(etcli::option_action::append));
static_assert(!etcli::option_takes_value(etcli::option_action::set_true));
static_assert(!etcli::option_takes_value(etcli::option_action::set_false));
static_assert(!etcli::option_takes_value(etcli::option_action::count));

// --- Long flag --------------------------------------------------------------
constexpr std::array<std::string_view, 1> long_flag{"--verbose"};
constexpr auto                            r_long_flag = run<tree>(long_flag);
static_assert(r_long_flag.parse_.size() == 1);
static_assert(r_long_flag.parse_[0].option_index() == 0);
static_assert(!r_long_flag.parse_[0].has_value());
static_assert(!r_long_flag.parse_.has_error());
static_assert(r_long_flag.cursor_index_ == 1);

// --- Long attached value: --output=file -------------------------------------
constexpr std::array<std::string_view, 1> long_attached{"--output=file.txt"};
constexpr auto                            r_long_attached = run<tree>(long_attached);
static_assert(r_long_attached.parse_.size() == 1);
static_assert(r_long_attached.parse_[0].option_index() == 1);
static_assert(r_long_attached.parse_[0].has_value());
static_assert(r_long_attached.parse_[0].value() == "file.txt");
static_assert(r_long_attached.cursor_index_ == 1);

// --- Long separate value: --output file -------------------------------------
constexpr std::array<std::string_view, 2> long_separate{"--output", "file.txt"};
constexpr auto                            r_long_separate = run<tree>(long_separate);
static_assert(r_long_separate.parse_.size() == 1);
static_assert(r_long_separate.parse_[0].option_index() == 1);
static_assert(r_long_separate.parse_[0].value() == "file.txt");
static_assert(r_long_separate.cursor_index_ == 2);

// --- Long alias resolves to the canonical option index ----------------------
constexpr std::array<std::string_view, 1> long_alias{"--out=x"};
constexpr auto                            r_long_alias = run<tree>(long_alias);
static_assert(r_long_alias.parse_[0].option_index() == 1);
static_assert(r_long_alias.parse_[0].value() == "x");

// --- Empty attached value: --output= is an empty value, not a missing one ----
constexpr std::array<std::string_view, 1> long_empty{"--output="};
constexpr auto                            r_long_empty = run<tree>(long_empty);
static_assert(r_long_empty.parse_.size() == 1);
static_assert(r_long_empty.parse_[0].has_value());
static_assert(r_long_empty.parse_[0].value().empty());
static_assert(!r_long_empty.parse_.has_error());

// --- Unknown long option is a structured error ------------------------------
constexpr std::array<std::string_view, 1> unknown_long{"--nope"};
constexpr auto                            r_unknown_long = run<tree>(unknown_long);
static_assert(r_unknown_long.parse_.has_error());
static_assert(r_unknown_long.parse_.error().kind() == etcli::option_error_kind::unknown_long_option);
static_assert(r_unknown_long.parse_.error().token() == "--nope");

// --- A flag long option given a value is an unexpected value -----------------
constexpr std::array<std::string_view, 1> flag_value{"--verbose=1"};
constexpr auto                            r_flag_value = run<tree>(flag_value);
static_assert(r_flag_value.parse_.has_error());
static_assert(r_flag_value.parse_.error().kind() == etcli::option_error_kind::unexpected_value);

// --- A value option ending input is a missing value -------------------------
constexpr std::array<std::string_view, 1> missing_value{"--output"};
constexpr auto                            r_missing_value = run<tree>(missing_value);
static_assert(r_missing_value.parse_.has_error());
static_assert(r_missing_value.parse_.error().kind() == etcli::option_error_kind::missing_value);

// --- Short flag -------------------------------------------------------------
constexpr std::array<std::string_view, 1> short_flag{"-v"};
constexpr auto                            r_short_flag = run<tree>(short_flag);
static_assert(r_short_flag.parse_.size() == 1);
static_assert(r_short_flag.parse_[0].option_index() == 0);
static_assert(!r_short_flag.parse_[0].has_value());

// --- Short attached value: -ofile -------------------------------------------
constexpr std::array<std::string_view, 1> short_attached{"-ofile"};
constexpr auto                            r_short_attached = run<tree>(short_attached);
static_assert(r_short_attached.parse_.size() == 1);
static_assert(r_short_attached.parse_[0].option_index() == 1);
static_assert(r_short_attached.parse_[0].value() == "file");

// --- Short separate value: -o file ------------------------------------------
constexpr std::array<std::string_view, 2> short_separate{"-o", "file"};
constexpr auto                            r_short_separate = run<tree>(short_separate);
static_assert(r_short_separate.parse_[0].option_index() == 1);
static_assert(r_short_separate.parse_[0].value() == "file");
static_assert(r_short_separate.cursor_index_ == 2);

// --- Boolean bundle: -vf ----------------------------------------------------
constexpr std::array<std::string_view, 1> bundle{"-vf"};
constexpr auto                            r_bundle = run<tree>(bundle);
static_assert(r_bundle.parse_.size() == 2);
static_assert(r_bundle.parse_[0].option_index() == 0);
static_assert(r_bundle.parse_[1].option_index() == 2);
static_assert(!r_bundle.parse_.has_error());

// --- Count bundle: -nnn records three occurrences of the same option --------
constexpr std::array<std::string_view, 1> count_bundle{"-nnn"};
constexpr auto                            r_count_bundle = run<tree>(count_bundle);
static_assert(r_count_bundle.parse_.size() == 3);
static_assert(r_count_bundle.parse_[0].option_index() == 5);
static_assert(r_count_bundle.parse_[2].option_index() == 5);

// --- Bundle ending in a value-taking option with attached remainder ---------
constexpr std::array<std::string_view, 1> bundle_value{"-fovalue"};
constexpr auto                            r_bundle_value = run<tree>(bundle_value);
static_assert(r_bundle_value.parse_.size() == 2);
static_assert(r_bundle_value.parse_[0].option_index() == 2); // -f flag
static_assert(r_bundle_value.parse_[1].option_index() == 1); // -o value
static_assert(r_bundle_value.parse_[1].value() == "value");

// --- Bundle ending in a value-taking option taking the next token -----------
constexpr std::array<std::string_view, 2> bundle_separate{"-fo", "val"};
constexpr auto                            r_bundle_separate = run<tree>(bundle_separate);
static_assert(r_bundle_separate.parse_.size() == 2);
static_assert(r_bundle_separate.parse_[1].option_index() == 1);
static_assert(r_bundle_separate.parse_[1].value() == "val");
static_assert(r_bundle_separate.cursor_index_ == 2);

// --- Unknown short option is a structured error -----------------------------
constexpr std::array<std::string_view, 1> unknown_short{"-x"};
constexpr auto                            r_unknown_short = run<tree>(unknown_short);
static_assert(r_unknown_short.parse_.has_error());
static_assert(r_unknown_short.parse_.error().kind() == etcli::option_error_kind::unknown_short_option);
static_assert(r_unknown_short.parse_.error().short_name() == 'x');

// --- A value-taking short option ending input is a missing value ------------
constexpr std::array<std::string_view, 1> short_missing{"-o"};
constexpr auto                            r_short_missing = run<tree>(short_missing);
static_assert(r_short_missing.parse_.has_error());
static_assert(r_short_missing.parse_.error().kind() == etcli::option_error_kind::missing_value);
static_assert(r_short_missing.parse_.error().short_name() == 'o');

// --- `-` alone is a positional, not an option -------------------------------
constexpr std::array<std::string_view, 1> lone_dash{"-"};
constexpr auto                            r_lone_dash = run<tree>(lone_dash);
static_assert(r_lone_dash.parse_.size() == 0);
static_assert(!r_lone_dash.parse_.has_error());
static_assert(r_lone_dash.cursor_index_ == 0); // left for the positional stage

// --- `--` terminates option recognition and is consumed ---------------------
constexpr std::array<std::string_view, 3> terminated{"--verbose", "--", "--output"};
constexpr auto                            r_terminated = run<tree>(terminated);
static_assert(r_terminated.parse_.size() == 1);
static_assert(r_terminated.parse_[0].option_index() == 0);
static_assert(r_terminated.parse_.terminated());
static_assert(r_terminated.cursor_index_ == 2);     // left at the post-`--` tail
static_assert(r_terminated.cursor_remaining_ == 1); // "--output" is positional now

// --- A positional token stops option recognition ----------------------------
constexpr std::array<std::string_view, 2> positional{"--verbose", "file"};
constexpr auto                            r_positional = run<tree>(positional);
static_assert(r_positional.parse_.size() == 1);
static_assert(!r_positional.parse_.terminated());
static_assert(r_positional.cursor_index_ == 1); // cursor rests on "file"
static_assert(r_positional.cursor_remaining_ == 1);

// --- A separate value consumes the next whole token even if option-shaped -----
// `--output -x`: the token after a value-taking option is its value by the GNU
// required_argument rule, so `-x` binds as the value and is not an option.
constexpr std::array<std::string_view, 2> value_eats_option{"--output", "-x"};
constexpr auto                            r_value_eats_option = run<tree>(value_eats_option);
static_assert(r_value_eats_option.parse_.size() == 1);
static_assert(r_value_eats_option.parse_[0].option_index() == 1);
static_assert(r_value_eats_option.parse_[0].value() == "-x");
static_assert(!r_value_eats_option.parse_.has_error());
static_assert(r_value_eats_option.cursor_index_ == 2);

// --- A separate value consumes `--` as a literal value, not as a terminator ---
constexpr std::array<std::string_view, 2> value_eats_terminator{"--output", "--"};
constexpr auto                            r_value_eats_terminator = run<tree>(value_eats_terminator);
static_assert(r_value_eats_terminator.parse_.size() == 1);
static_assert(r_value_eats_terminator.parse_[0].value() == "--");
static_assert(!r_value_eats_terminator.parse_.terminated());
static_assert(!r_value_eats_terminator.parse_.has_error());
static_assert(r_value_eats_terminator.cursor_index_ == 2);

// --- A short separate value likewise consumes the next whole token ------------
constexpr std::array<std::string_view, 2> short_value_eats_option{"-o", "--force"};
constexpr auto                            r_short_value_eats_option = run<tree>(short_value_eats_option);
static_assert(r_short_value_eats_option.parse_.size() == 1);
static_assert(r_short_value_eats_option.parse_[0].option_index() == 1);
static_assert(r_short_value_eats_option.parse_[0].value() == "--force");
static_assert(!r_short_value_eats_option.parse_.has_error());

// --- `--` as the very last token terminates and leaves an empty tail ----------
constexpr std::array<std::string_view, 1> terminator_last{"--"};
constexpr auto                            r_terminator_last = run<tree>(terminator_last);
static_assert(r_terminator_last.parse_.size() == 0);
static_assert(r_terminator_last.parse_.terminated());
static_assert(!r_terminator_last.parse_.has_error());
static_assert(r_terminator_last.cursor_index_ == 1); // consumed
static_assert(r_terminator_last.cursor_remaining_ == 0);

// --- Occurrence capacity exhaustion is a structured error -------------------
constexpr std::array<std::string_view, 3> overflow{"-v", "-f", "-d"};
constexpr auto                            r_overflow = run<tree, 2>(overflow);
static_assert(r_overflow.parse_.size() == 2);
static_assert(r_overflow.parse_.has_error());
static_assert(r_overflow.parse_.error().kind() == etcli::option_error_kind::capacity_exceeded);

} // namespace

TEST_CASE("long option forms parse into raw occurrences", "[parser][options][long]") {
  std::array<std::string_view, 3> const tokens{"--verbose", "--output", "out.bin"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(0, cursor);

  REQUIRE(parsed.size() == 2);
  REQUIRE(parsed[0].option_index() == 0);
  REQUIRE_FALSE(parsed[0].has_value());
  REQUIRE(parsed[1].option_index() == 1);
  REQUIRE(parsed[1].value() == "out.bin");
  REQUIRE_FALSE(parsed.has_error());
  REQUIRE(cursor.exhausted());
}

TEST_CASE("a boolean short bundle expands to one occurrence per flag", "[parser][options][short][bundle]") {
  std::array<std::string_view, 1> const tokens{"-vfd"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(0, cursor);

  REQUIRE(parsed.size() == 3);
  REQUIRE(parsed[0].option_index() == 0);
  REQUIRE(parsed[1].option_index() == 2);
  REQUIRE(parsed[2].option_index() == 4);
  REQUIRE(parsed.occurrences().size() == 3);
}

TEST_CASE("a value-taking option inside a bundle absorbs the remainder", "[parser][options][short][bundle]") {
  std::array<std::string_view, 1> const tokens{"-fInclude.h"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(0, cursor);

  REQUIRE(parsed.size() == 2);
  REQUIRE(parsed[0].option_index() == 2); // -f flag
  REQUIRE(parsed[1].option_index() == 3); // -I append value
  REQUIRE(parsed[1].value() == "nclude.h");
}

TEST_CASE("the -- terminator stops recognition and leaves a borrowed tail", "[parser][options][terminator]") {
  std::array<std::string_view, 4> const tokens{"-v", "--", "-o", "positional"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(0, cursor);

  REQUIRE(parsed.size() == 1);
  REQUIRE(parsed[0].option_index() == 0);
  REQUIRE(parsed.terminated());
  REQUIRE(cursor.index() == 2);
  auto const tail = cursor.remaining_view();
  REQUIRE(tail.size() == 2);
  REQUIRE(tail[0] == "-o");
  REQUIRE(tail[1] == "positional");
}

TEST_CASE("an unknown option surfaces a structured error without formatting", "[parser][options][error]") {
  std::array<std::string_view, 2> const tokens{"--verbose", "--unknown"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const parsed = etcli::parse_options<tree>(0, cursor);

  REQUIRE(parsed.size() == 1); // --verbose recorded before the failure
  REQUIRE(parsed.has_error());
  REQUIRE(parsed.error().kind() == etcli::option_error_kind::unknown_long_option);
  REQUIRE(parsed.error().token() == "--unknown");
}

TEST_CASE("both entry points agree on the same option token stream", "[parser][options][input]") {
  // The same tokens through argc/argv and through a string-view span parse
  // identically, matching the test-spec happy-path scenario.
  char const*            raw[]        = {"tool", "-o", "file", "--force"};
  auto const             process_args = etcli::borrowed_arguments::from_process(4, raw);
  etcli::argument_cursor process_cursor{process_args};

  std::array<std::string_view, 3> const span_tokens{"-o", "file", "--force"};
  auto const                            span_args = etcli::borrowed_arguments::from_arguments(span_tokens);
  etcli::argument_cursor                span_cursor{span_args};

  auto const from_process = etcli::parse_options<tree>(0, process_cursor);
  auto const from_span    = etcli::parse_options<tree>(0, span_cursor);

  REQUIRE(from_process == from_span);
  REQUIRE(from_process.size() == 2);
  REQUIRE(from_process[0].value() == "file");
  REQUIRE(from_process[1].option_index() == 2);
}
