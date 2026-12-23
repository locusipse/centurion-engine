#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// A representative nested tree covering the whole parser grammar surface:
// a root command with an inherited option, one subcommand carrying local flag
// and value options, and required/optional/variadic positionals. Authored
// root-to-leaf; the indices the parse_error context reports are fixed here.
//
//   tool (pre-order index 0)
//     options: 0 --config/-c set text   (inherited by children)
//     copy (pre-order index 1)
//       options: 0 --force/-f  set_true (local flag)
//                1 --output/-o set text (local value)
//       positionals: 0 source (required, max 1)
//                    1 dest   (required, max 1)
//                    2 extra  (optional, max 3 — variadic tail)
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Parse-error fixture",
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
                                                   .action_     = etcli::option_action::set})),
        .positionals_ = etcli::positionals(
            etcli::pos({.name_ = "source", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_ = "dest", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_ = "extra", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
    })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t copy_index = 1;

// Run command selection over a caller-owned token span in constant evaluation and
// classify the residual token, at the cursor selection leaves, as an unknown
// command. The tokens used here are genuine command-position misses, the case the
// orchestrator resolves to unknown_command.
template <auto const& Tree>
consteval auto selection_error(std::span<std::string_view const> tokens) -> etcli::parse_error {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             selection = etcli::select_command<Tree>(cursor);
  return etcli::unknown_command_error(selection, cursor);
}

// Run option parsing at a command and map the first grammar signal to a canonical
// parse_error. The occurrence bound is a template parameter so a capacity overflow
// can be provoked with a small store.
template <auto const& Tree, std::size_t Max = etcli::default_max_occurrences>
consteval auto option_error(std::size_t command_index, std::span<std::string_view const> tokens) -> etcli::parse_error {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             parsed = etcli::parse_options<Tree, Max>(command_index, cursor);
  return etcli::to_parse_error(parsed.error(), command_index);
}

// Run positional assignment at a command and map the first grammar signal to a
// canonical parse_error, with a template-parameter occurrence bound.
template <auto const& Tree, std::size_t Max = etcli::default_max_positional_occurrences>
consteval auto positional_error(std::size_t command_index, std::span<std::string_view const> tokens) -> etcli::parse_error {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             parsed = etcli::parse_positionals<Tree, Max>(command_index, cursor);
  return etcli::to_parse_error(parsed.error(), command_index);
}

// === Selection stage -> canonical error =====================================

// A token that names no subcommand of the root maps to unknown_command, carrying
// the offending token, its index, and the command whose children were searched.
constexpr std::array<std::string_view, 1> unknown_root_command{"bogus"};
constexpr auto                            e_unknown_command = selection_error<tree>(unknown_root_command);
static_assert(e_unknown_command.failed());
static_assert(e_unknown_command.category() == etcli::parse_error_category::unknown_command);
static_assert(e_unknown_command.token() == "bogus");
static_assert(e_unknown_command.token_index() == 0);
static_assert(e_unknown_command.command_index() == 0); // searched tool's children
static_assert(e_unknown_command.option_index() == etcli::npos);
static_assert(e_unknown_command.positional_index() == etcli::npos);

// The command context is the selected command, not always the root: a stray token
// after `copy` reports `copy` as the searched command.
constexpr std::array<std::string_view, 2> unknown_nested_command{"copy", "zzz"};
constexpr auto                            e_unknown_nested = selection_error<tree>(unknown_nested_command);
static_assert(e_unknown_nested.category() == etcli::parse_error_category::unknown_command);
static_assert(e_unknown_nested.token() == "zzz");
static_assert(e_unknown_nested.token_index() == 1);
static_assert(e_unknown_nested.command_index() == copy_index);

// An exhausted selection is not a failure; it maps to a `none` value.
constexpr std::array<std::string_view, 1> just_copy{"copy"};
constexpr auto                            e_selection_none = selection_error<tree>(just_copy);
static_assert(!e_selection_none.failed());
static_assert(e_selection_none.category() == etcli::parse_error_category::none);

// === Option stage -> canonical error ========================================

// An unknown long option: no owning declaration, so the searched command is
// recorded with an npos option.
constexpr std::array<std::string_view, 1> unknown_long{"--nope"};
constexpr auto                            e_unknown_long = option_error<tree>(copy_index, unknown_long);
static_assert(e_unknown_long.category() == etcli::parse_error_category::unknown_long_option);
static_assert(e_unknown_long.token() == "--nope");
static_assert(e_unknown_long.token_index() == 0);
static_assert(e_unknown_long.command_index() == copy_index);
static_assert(e_unknown_long.option_index() == etcli::npos);

// An unknown short option carries the offending cluster character.
constexpr std::array<std::string_view, 1> unknown_short{"-x"};
constexpr auto                            e_unknown_short = option_error<tree>(copy_index, unknown_short);
static_assert(e_unknown_short.category() == etcli::parse_error_category::unknown_short_option);
static_assert(e_unknown_short.short_name() == 'x');
static_assert(e_unknown_short.command_index() == copy_index);
static_assert(e_unknown_short.option_index() == etcli::npos);

// A local value option supplied no value maps to missing_option_value and names
// the exact declaring command and option.
constexpr std::array<std::string_view, 1> missing_local_value{"--output"};
constexpr auto                            e_missing_value = option_error<tree>(copy_index, missing_local_value);
static_assert(e_missing_value.category() == etcli::parse_error_category::missing_option_value);
static_assert(e_missing_value.token() == "--output");
static_assert(e_missing_value.command_index() == copy_index);
static_assert(e_missing_value.option_index() == 1); // --output is copy's option 1

// The declaration context of a matched-option error follows inheritance: a missing
// value on the root-declared `--config`, parsed at `copy`, names the root as the
// declaring command.
constexpr std::array<std::string_view, 1> missing_inherited_value{"--config"};
constexpr auto                            e_missing_inherited = option_error<tree>(copy_index, missing_inherited_value);
static_assert(e_missing_inherited.category() == etcli::parse_error_category::missing_option_value);
static_assert(e_missing_inherited.command_index() == 0); // --config declared on tool
static_assert(e_missing_inherited.option_index() == 0);

// A flag option given an attached value maps to unexpected_option_value and names
// the offending option.
constexpr std::array<std::string_view, 1> unexpected_value{"--force=on"};
constexpr auto                            e_unexpected = option_error<tree>(copy_index, unexpected_value);
static_assert(e_unexpected.category() == etcli::parse_error_category::unexpected_option_value);
static_assert(e_unexpected.token() == "--force=on");
static_assert(e_unexpected.command_index() == copy_index);
static_assert(e_unexpected.option_index() == 0); // --force is copy's option 0

// An occurrence store overflow maps to capacity_exceeded; it concerns the
// container, so no single option is named.
constexpr std::array<std::string_view, 3> option_overflow{"-f", "-o", "out"};
constexpr auto                            e_option_capacity = option_error<tree, 1>(copy_index, option_overflow);
static_assert(e_option_capacity.category() == etcli::parse_error_category::capacity_exceeded);
static_assert(e_option_capacity.command_index() == copy_index);
static_assert(e_option_capacity.option_index() == etcli::npos);

// A well-formed option run maps to a `none` value.
constexpr std::array<std::string_view, 1> clean_option{"-f"};
constexpr auto                            e_option_none = option_error<tree>(copy_index, clean_option);
static_assert(!e_option_none.failed());

// === Positional stage -> canonical error ====================================

// A missing required slot maps to missing_required_positional, naming the slot and
// its command; the token is empty (the value never appeared).
constexpr std::array<std::string_view, 1> only_source{"in.txt"};
constexpr auto                            e_missing_required = positional_error<tree>(copy_index, only_source);
static_assert(e_missing_required.category() == etcli::parse_error_category::missing_required_positional);
static_assert(e_missing_required.command_index() == copy_index);
static_assert(e_missing_required.positional_index() == 1); // "dest"
static_assert(e_missing_required.token().empty());

// Tokens beyond the last declared slot map to too_many_positionals; the extra
// token belongs to no slot, so the positional index is npos.
constexpr std::array<std::string_view, 6> too_many{"a", "b", "c", "d", "e", "f"};
constexpr auto                            e_too_many = positional_error<tree>(copy_index, too_many);
static_assert(e_too_many.category() == etcli::parse_error_category::too_many_positionals);
static_assert(e_too_many.token() == "f");
static_assert(e_too_many.token_index() == 5);
static_assert(e_too_many.command_index() == copy_index);
static_assert(e_too_many.positional_index() == etcli::npos);

// A positional occurrence-store overflow maps to capacity_exceeded, naming the
// slot being filled when the bound was reached.
constexpr std::array<std::string_view, 2> positional_overflow{"a", "b"};
constexpr auto                            e_positional_capacity = positional_error<tree, 1>(copy_index, positional_overflow);
static_assert(e_positional_capacity.category() == etcli::parse_error_category::capacity_exceeded);
static_assert(e_positional_capacity.command_index() == copy_index);
static_assert(e_positional_capacity.positional_index() == 1);

// A well-formed positional run maps to a `none` value.
constexpr std::array<std::string_view, 2> clean_positionals{"in.txt", "out.txt"};
constexpr auto                            e_positional_none = positional_error<tree>(copy_index, clean_positionals);
static_assert(!e_positional_none.failed());

// === Exhaustive-taxonomy sanity =============================================
//
// A total, `default`-free classifier over every category. Its existence forces a
// compile error if a category is added to parse_error_category without extending
// this switch — the same closure guarantee the stage adapters rely on. It also
// proves each category is a distinct, addressable value.

constexpr auto is_capacity_category(etcli::parse_error_category category) -> bool {
  switch (category) {
  case etcli::parse_error_category::none:
  case etcli::parse_error_category::unknown_command:
  case etcli::parse_error_category::unknown_long_option:
  case etcli::parse_error_category::unknown_short_option:
  case etcli::parse_error_category::missing_option_value:
  case etcli::parse_error_category::unexpected_option_value:
  case etcli::parse_error_category::unknown_choice:
  case etcli::parse_error_category::rejected_value:
  case etcli::parse_error_category::missing_required_positional:
  case etcli::parse_error_category::too_many_positionals:
  case etcli::parse_error_category::missing_required_option:
  case etcli::parse_error_category::constraint_violated:
    return false;
  case etcli::parse_error_category::capacity_exceeded:
    return true;
  }
  return false;
}

static_assert(is_capacity_category(e_option_capacity.category()));
static_assert(is_capacity_category(e_positional_capacity.category()));
static_assert(!is_capacity_category(e_unknown_command.category()));

} // namespace

// A runtime pass over a realistic argv block: selection stops at `--config` (a
// normal stop — a residual option, not an unknown command, so the pipeline does
// not classify it as one), then the inherited value option ends the input with no
// value and the option adapter surfaces the canonical error with the borrowed
// token and inherited-declaration context intact.
TEST_CASE("mapping grammar signals yields canonical parse errors", "[parse-errors]") {
  char const* raw[]     = {"tool", "copy", "--config"};
  auto const  arguments = etcli::borrowed_arguments::from_process(3, raw);

  etcli::argument_cursor cursor{arguments};
  auto const             selection = etcli::select_command<tree>(cursor);
  REQUIRE(selection.index() == copy_index); // copy selected; residual is an option

  auto const options        = etcli::parse_options<tree>(selection.index(), cursor);
  auto const option_failure = etcli::to_parse_error(options.error(), selection.index());

  REQUIRE(option_failure.failed());
  REQUIRE(option_failure.category() == etcli::parse_error_category::missing_option_value);
  REQUIRE(option_failure.token() == "--config");
  REQUIRE(option_failure.command_index() == 0); // --config inherited from tool
  REQUIRE(option_failure.option_index() == 0);
}

TEST_CASE("a well-formed parse produces no canonical error", "[parse-errors]") {
  char const* raw[]     = {"tool", "copy", "--config", "cfg.ini", "-f", "in.txt", "out.txt"};
  auto const  arguments = etcli::borrowed_arguments::from_process(7, raw);

  etcli::argument_cursor cursor{arguments};
  auto const             selection   = etcli::select_command<tree>(cursor);
  auto const             options     = etcli::parse_options<tree>(selection.index(), cursor);
  auto const             positionals = etcli::parse_positionals<tree>(selection.index(), cursor);

  // Every option and positional token was consumed and valid, so both stage
  // adapters map to a `none` value and the cursor is exhausted.
  REQUIRE(cursor.exhausted());
  REQUIRE_FALSE(etcli::to_parse_error(options.error(), selection.index()).failed());
  REQUIRE_FALSE(etcli::to_parse_error(positionals.error(), selection.index()).failed());
}
