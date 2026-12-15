// @file results.t.cpp
// @brief Unit tests for defaults, positional conversion and `result_from`.
//
// One tree serves every case: a root with options of every kind and action
// (inherited by its subcommand) and a subcommand with a required signed
// positional, an optional positional with a default and a variadic one. Whole
// parses and whole results are built under `static_assert`, so a result that
// depended on anything but constant evaluation would stop compiling. The one
// exception is a floating value: the pinned libc++ cannot convert one in a
// constant expression, so floating cases run at run time on a tree of their own.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// Root options, by index: 0 --level, 1 --tag, 2 --verbose, 3 --color,
// 4 --format, 5 --name, 6 --limit.
// copy options: 0 --force, 1 --include. copy positionals: 0 delta, 1 mode, 2 files.
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Results fixture",
    .options_ = etcli::options(
        etcli::opt({.long_name_     = "--level",
                    .short_name_    = 'l',
                    .description_   = "Verbosity level",
                    .value_         = etcli::value_kind::signed_integer,
                    .action_        = etcli::option_action::set,
                    .default_value_ = "3"}),
        etcli::opt({.long_name_  = "--tag",
                    .short_name_ = 't',
                    .value_      = etcli::value_kind::text,
                    .action_     = etcli::option_action::append}),
        etcli::opt({.long_name_  = "--verbose",
                    .short_name_ = 'v',
                    .value_      = etcli::value_kind::boolean,
                    .action_     = etcli::option_action::count}),
        etcli::opt({.long_name_     = "--color",
                    .description_   = "Colour the output",
                    .value_         = etcli::value_kind::boolean,
                    .action_        = etcli::option_action::set_true,
                    .negatable_     = true,
                    .default_value_ = "true"}),
        etcli::opt({.long_name_     = "--format",
                    .value_         = etcli::value_kind::choice,
                    .action_        = etcli::option_action::set,
                    .default_value_ = "text",
                    .completion_    = etcli::choice_completion("json", "text")}),
        etcli::opt({.long_name_ = "--name", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set}),
        etcli::opt({.long_name_     = "--limit",
                    .value_         = etcli::value_kind::unsigned_integer,
                    .action_        = etcli::option_action::set,
                    .default_value_ = "10"})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "copy",
        .summary_     = "Copy files",
        .options_     = etcli::options(etcli::opt({.long_name_  = "--force",
                                                   .short_name_ = 'f',
                                                   .value_      = etcli::value_kind::boolean,
                                                   .action_     = etcli::option_action::set_true}),
                                       etcli::opt({.long_name_     = "--include",
                                                   .short_name_    = 'I',
                                                   .value_         = etcli::value_kind::text,
                                                   .action_        = etcli::option_action::append,
                                                   .default_value_ = "all"})),
        .positionals_ = etcli::positionals(
            etcli::pos({.name_ = "delta", .description_ = "Signed offset", .value_ = etcli::value_kind::signed_integer}),
            etcli::pos({.name_          = "mode",
                        .description_   = "Copy mode",
                        .value_         = etcli::value_kind::choice,
                        .required_      = false,
                        .default_value_ = "fast",
                        .completion_    = etcli::choice_completion("fast", "slow")}),
            etcli::pos({.name_ = "files", .value_ = etcli::value_kind::text, .required_ = false, .maximum_count_ = 3})),
    })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root = 0;
constexpr std::size_t copy = 1;

using root_result = etcli::command_result<tree, root>;
using copy_result = etcli::command_result<tree, copy>;

// The field types (SPEC-RES-4): a span over caller storage for an append option
// and a variadic positional, a uint64 for a count, the scalar for the rest.
static_assert(std::same_as<etcli::option_result_type<tree, root, 0>, std::int64_t>);
static_assert(std::same_as<etcli::option_result_type<tree, root, 1>, std::span<std::string_view>>);
static_assert(std::same_as<etcli::option_result_type<tree, root, 2>, std::uint64_t>);
static_assert(std::same_as<etcli::option_result_type<tree, root, 3>, bool>);
static_assert(std::same_as<etcli::option_result_type<tree, root, 4>, etcli::choice_value>);
static_assert(std::same_as<etcli::option_result_type<tree, root, 6>, std::uint64_t>);
static_assert(std::same_as<etcli::option_value_type<tree, root, 1>, std::string_view>);
static_assert(std::same_as<etcli::option_value_type<tree, root, 2>, bool>);
static_assert(std::same_as<etcli::positional_result_type<tree, copy, 0>, std::int64_t>);
static_assert(std::same_as<etcli::positional_result_type<tree, copy, 1>, etcli::choice_value>);
static_assert(std::same_as<etcli::positional_result_type<tree, copy, 2>, std::span<std::string_view>>);
static_assert(std::same_as<etcli::positional_value_type<tree, copy, 2>, std::string_view>);
static_assert(std::same_as<root_result, std::tuple<std::int64_t, std::span<std::string_view>, std::uint64_t, bool,
                                                   etcli::choice_value, std::string_view, std::uint64_t>>);
static_assert(
    std::same_as<copy_result,
                 std::tuple<bool, std::span<std::string_view>, std::int64_t, etcli::choice_value, std::span<std::string_view>>>);

constexpr auto same_texts(std::span<std::string_view const> actual, std::initializer_list<std::string_view> expected) -> bool {
  return std::ranges::equal(actual, expected);
}

// Parse the tokens and build the result of `Command` in one constant evaluation,
// because a result's spans die with its storage, and hand the result to `check`.
template <std::size_t Command, typename Check>
consteval auto result_satisfies(std::span<std::string_view const> tokens, Check check) -> bool {
  auto const arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const state     = etcli::parse<tree>(arguments);
  if (state.failed()) {
    return false;
  }
  etcli::result_storage<tree, Command> storage{};
  auto const                           result = etcli::result_from<tree, Command>(state, storage);
  return result.has_value() && check(*result);
}

template <std::size_t Capacity = 2048>
consteval auto help_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(tree, command, sink);
  return sink.view() == expected;
}

// The tokens of a whole command line that exercises every field of both commands.
constexpr std::array<std::string_view, 15> full_line{"copy", "--level", "9", "-vv", "-tx",  "--tag", "y", "--no-color",
                                                     "-f",   "-I",      "h", "12",  "slow", "a",     "b"};

// A tree whose only value kind is floating, run at run time (see the file header).
constexpr auto floating_tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Floating fixture",
    .options_     = etcli::options(etcli::opt({.long_name_     = "--ratio",
                                               .value_         = etcli::value_kind::floating,
                                               .action_        = etcli::option_action::set,
                                               .default_value_ = "0.5"}),
                                   etcli::opt({.long_name_ = "--scale", .value_ = etcli::value_kind::floating})),
    .positionals_ = etcli::positionals(
        etcli::pos({.name_ = "weight", .value_ = etcli::value_kind::floating, .required_ = false, .default_value_ = "-1.5e1"})),
});

static_assert(etcli::valid(floating_tree));

} // namespace

// --- defaults (SPEC-OPT-10, SPEC-ACT-4) ---------------------------------------

TEST_CASE("absent options read their converted defaults from the typed result", "[results][defaults]") {
  static_assert(result_satisfies<root>({}, [](root_result const& result) {
    return std::get<0>(result) == 3 && std::get<1>(result).empty() && std::get<2>(result) == 0 && std::get<3>(result) &&
           std::get<4>(result) == etcli::choice_value{1} && std::get<5>(result).empty() && std::get<6>(result) == 10;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("a default is not an occurrence", "[results][defaults]") {
  std::array<std::string_view, 0> none{};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(none));
  REQUIRE_FALSE(state.failed());

  auto const level = etcli::apply_option_action<tree, root, 0>(state.options().occurrences());
  auto const color = etcli::apply_option_action<tree, root, 3>(state.options().occurrences());
  REQUIRE(level->value() == 3);
  REQUIRE(level->count() == 0);
  REQUIRE_FALSE(level->present());
  REQUIRE(color->value());
  REQUIRE(color->count() == 0);
  REQUIRE_FALSE(color->present());
  REQUIRE_FALSE(state.option_present(root, 0));
}

TEST_CASE("a default satisfies neither a required option nor a constraint group", "[results][defaults]") {
  constexpr auto required_tree = etcli::cmd({
      .name_        = "tool",
      .summary_     = "Required default",
      .options_     = etcli::options(etcli::opt({.long_name_     = "--out",
                                                 .value_         = etcli::value_kind::text,
                                                 .action_        = etcli::option_action::set,
                                                 .required_      = true,
                                                 .default_value_ = "a.out"}),
                                     etcli::opt({.long_name_     = "--json",
                                                 .value_         = etcli::value_kind::boolean,
                                                 .action_        = etcli::option_action::set_true,
                                                 .negatable_     = true,
                                                 .default_value_ = "true"})),
      .constraints_ = etcli::constraints(
          etcli::constraint({.kind_ = etcli::constraint_kind::at_least_one, .members_ = etcli::members("--json")})),
  });
  static_assert(etcli::valid(required_tree));

  std::array<std::string_view, 0> none{};
  auto const                      state = etcli::parse<required_tree>(etcli::borrowed_arguments::from_arguments(none));
  REQUIRE(state.error().category() == etcli::parse_error_category::missing_required_option);

  std::array<std::string_view, 2> out{"--out", "x"};
  auto const                      given = etcli::parse<required_tree>(etcli::borrowed_arguments::from_arguments(out));
  REQUIRE(given.error().category() == etcli::parse_error_category::constraint_violated);
}

TEST_CASE("an occurrence replaces a default, and a negated flag turns a default-on flag off", "[results][defaults]") {
  static_assert(result_satisfies<root>(
      std::array<std::string_view, 5>{"--level", "-2", "--no-color", "--format", "json"}, [](root_result const& result) {
        return std::get<0>(result) == -2 && !std::get<3>(result) && std::get<4>(result) == etcli::choice_value{0};
      }));
  // An append option's default is the one value stored until it is given.
  static_assert(result_satisfies<copy>(std::array<std::string_view, 2>{"copy", "1"},
                                       [](copy_result const& result) { return same_texts(std::get<1>(result), {"all"}); }));
  static_assert(result_satisfies<copy>(std::array<std::string_view, 6>{"copy", "-I", "x", "-I", "y", "1"},
                                       [](copy_result const& result) { return same_texts(std::get<1>(result), {"x", "y"}); }));
  SUCCEED("compile-time only");
}

TEST_CASE("an append default needs storage for its one value", "[results][defaults][error]") {
  std::array<std::string_view, 2> with_delta{"copy", "1"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(with_delta));
  REQUIRE_FALSE(state.failed());

  std::array<std::string_view, 1> storage{};
  auto const                      stored = etcli::apply_option_action<tree, copy, 1>(state.options().occurrences(), storage);
  REQUIRE(stored->values().size() == 1);
  REQUIRE(stored->values()[0] == "all");
  REQUIRE(stored->count() == 0);
  REQUIRE_FALSE(stored->present());

  auto const empty = etcli::apply_option_action<tree, copy, 1>(state.options().occurrences());
  REQUIRE(empty.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(empty.error().required_capacity_ == 1);
  REQUIRE(empty.error().available_capacity_ == 0);
}

TEST_CASE("floating defaults and values convert at run time", "[results][defaults][floating]") {
  std::array<std::string_view, 0>         none{};
  auto const                              absent = etcli::parse<floating_tree>(etcli::borrowed_arguments::from_arguments(none));
  etcli::result_storage<floating_tree, 0> storage{};
  auto const                              defaults = etcli::result_from<floating_tree, 0>(absent, storage);
  REQUIRE(defaults.has_value());
  REQUIRE(std::get<0>(*defaults) == 0.5);
  REQUIRE(std::get<1>(*defaults) == 0.0);
  REQUIRE(std::get<2>(*defaults) == -15.0);

  std::array<std::string_view, 3> tokens{"--ratio", "2.5", "1e2"};
  auto const                      given  = etcli::parse<floating_tree>(etcli::borrowed_arguments::from_arguments(tokens));
  auto const                      result = etcli::result_from<floating_tree, 0>(given, storage);
  REQUIRE(std::get<0>(*result) == 2.5);
  REQUIRE(std::get<2>(*result) == 100.0);
}

// --- help shows defaults (SPEC-RENDER-4, SPEC-RENDER-9) -----------------------

TEST_CASE("help shows an option's default after its description", "[results][help]") {
  // A default closes the annotation column: after the description, after
  // `(required)` and `(deprecated)`. An option with a default and no description
  // still gets the column.
  static_assert(help_is(root, "Results fixture\n"
                              "\n"
                              "Usage: tool [OPTIONS] <command>\n"
                              "\n"
                              "Options:\n"
                              "  -l, --level <int>         Verbosity level (default: 3)\n"
                              "  -t, --tag <text>\n"
                              "  -v, --verbose\n"
                              "      --color, --no-color   Colour the output (default: true)\n"
                              "      --format <json|text>  (default: text)\n"
                              "      --name <text>\n"
                              "      --limit <uint>        (default: 10)\n"
                              "\n"
                              "Commands:\n"
                              "  copy                      Copy files\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("help shows a positional's default, and inherited defaults under Global options", "[results][help]") {
  static_assert(help_is(copy, "Copy files\n"
                              "\n"
                              "Usage: tool copy [OPTIONS] <delta> [mode] [files...]\n"
                              "\n"
                              "Arguments:\n"
                              "  delta                     Signed offset\n"
                              "  mode                      Copy mode (default: fast)\n"
                              "  files\n"
                              "\n"
                              "Options:\n"
                              "  -f, --force\n"
                              "  -I, --include <text>      (default: all)\n"
                              "\n"
                              "Global options:\n"
                              "  -l, --level <int>         Verbosity level (default: 3)\n"
                              "  -t, --tag <text>\n"
                              "  -v, --verbose\n"
                              "      --color, --no-color   Colour the output (default: true)\n"
                              "      --format <json|text>  (default: text)\n"
                              "      --name <text>\n"
                              "      --limit <uint>        (default: 10)\n"));
  SUCCEED("compile-time only");
}

// --- positionals (SPEC-POS-5, SPEC-POS-6, SPEC-ACT-5) -------------------------

TEST_CASE("a signed positional yields an int64", "[results][positional]") {
  static_assert(result_satisfies<copy>(std::array<std::string_view, 2>{"copy", "12"}, [](copy_result const& result) {
    return std::same_as<std::remove_cvref_t<decltype(std::get<2>(result))>, std::int64_t> && std::get<2>(result) == 12;
  }));
  // After `--` a dash-led token is a positional, and a negative number converts.
  static_assert(result_satisfies<copy>(std::array<std::string_view, 3>{"copy", "--", "-7"},
                                       [](copy_result const& result) { return std::get<2>(result) == -7; }));
  SUCCEED("compile-time only");
}

TEST_CASE("a positional that is not a number fails with its token index", "[results][positional][error]") {
  std::array<std::string_view, 3> tokens{"copy", "-f", "abc"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));
  REQUIRE_FALSE(state.failed());

  auto const applied = etcli::apply_positional<tree, copy, 0>(state.positionals().occurrences());
  REQUIRE_FALSE(applied.has_value());
  REQUIRE(applied.error().category_ == etcli::option_action_error_category::conversion_failed);
  REQUIRE(applied.error().conversion_ == etcli::conversion_error{etcli::conversion_error_category::invalid, 0});
  REQUIRE(applied.error().token_index_ == 2);
  REQUIRE(applied.error().command_index_ == copy);
  REQUIRE(applied.error().positional_index_ == 0);
  REQUIRE(applied.error().option_index_ == etcli::npos);

  etcli::result_storage<tree, copy> storage{};
  auto const                        result = etcli::result_from<tree, copy>(state, storage);
  REQUIRE(result.error() == applied.error());

  std::array<std::string_view, 2> too_big{"copy", "99999999999999999999"};
  auto const                      big_state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(too_big));
  auto const                      big       = etcli::apply_positional<tree, copy, 0>(big_state.positionals().occurrences());
  REQUIRE(big.error().conversion_.category_ == etcli::conversion_error_category::out_of_range);
  REQUIRE(big.error().token_index_ == 1);
}

TEST_CASE("an absent optional positional holds its default, a given one converts", "[results][positional][defaults]") {
  static_assert(result_satisfies<copy>(std::array<std::string_view, 2>{"copy", "1"}, [](copy_result const& result) {
    return std::get<3>(result) == etcli::choice_value{0} && std::get<4>(result).empty();
  }));
  static_assert(result_satisfies<copy>(std::array<std::string_view, 3>{"copy", "1", "slow"},
                                       [](copy_result const& result) { return std::get<3>(result) == etcli::choice_value{1}; }));

  std::array<std::string_view, 2> tokens{"copy", "1"};
  auto const                      state  = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));
  auto const                      absent = etcli::apply_positional<tree, copy, 1>(state.positionals().occurrences());
  REQUIRE(absent->value() == etcli::choice_value{0});
  REQUIRE(absent->count() == 0);
  REQUIRE_FALSE(absent->present());

  std::array<std::string_view, 3> bad{"copy", "1", "medium"};
  auto const                      bad_state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(bad));
  auto const                      rejected  = etcli::apply_positional<tree, copy, 1>(bad_state.positionals().occurrences());
  REQUIRE(rejected.error().conversion_.category_ == etcli::conversion_error_category::unknown_choice);
  REQUIRE(rejected.error().token_index_ == 2);
}

TEST_CASE("a variadic positional is a span over the caller's storage", "[results][positional][storage]") {
  std::array<std::string_view, 5> tokens{"copy", "1", "slow", "a", "b"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));

  std::array<std::string_view, 3> storage{};
  auto const                      applied = etcli::apply_positional<tree, copy, 2>(state.positionals().occurrences(), storage);
  REQUIRE(applied->values().size() == 2);
  REQUIRE(applied->values().data() == storage.data());
  REQUIRE(applied->count() == 2);
  REQUIRE(applied->present());

  std::array<std::string_view, 1> small{};
  auto const                      overflow = etcli::apply_positional<tree, copy, 2>(state.positionals().occurrences(), small);
  REQUIRE(overflow.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(overflow.error().required_capacity_ == 2);
  REQUIRE(overflow.error().available_capacity_ == 1);
  REQUIRE(overflow.error().token_index_ == 4);
  REQUIRE(overflow.error().positional_index_ == 2);
  REQUIRE(small[0].empty());

  etcli::result_storage<tree, copy> owned{};
  auto const                        result = etcli::result_from<tree, copy>(state, owned);
  REQUIRE(std::get<4>(*result).data() == std::get<2>(owned.positionals_).data());
  REQUIRE(std::get<4>(*result).size() == 2);
  // The variadic positional's array is sized by its own `maximum_count_`.
  static_assert(std::tuple_size_v<std::remove_cvref_t<decltype(std::get<2>(owned.positionals_))>> == 3);
}

// --- result_from (SPEC-RES-3, SPEC-RES-4) -------------------------------------

TEST_CASE("one call turns a parse into the result of the matched command", "[results][result-from]") {
  static_assert(result_satisfies<copy>(full_line, [](copy_result const& result) {
    return std::get<0>(result) && same_texts(std::get<1>(result), {"h"}) && std::get<2>(result) == 12 &&
           std::get<3>(result) == etcli::choice_value{1} && same_texts(std::get<4>(result), {"a", "b"});
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("an ancestor's result holds the options the matched command inherits", "[results][result-from]") {
  static_assert(result_satisfies<root>(full_line, [](root_result const& result) {
    return std::get<0>(result) == 9 && same_texts(std::get<1>(result), {"x", "y"}) && std::get<2>(result) == 2 &&
           !std::get<3>(result) && std::get<4>(result) == etcli::choice_value{1} && std::get<5>(result).empty() &&
           std::get<6>(result) == 10;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("result_from reports the first failure, options before positionals", "[results][result-from][error]") {
  std::array<std::string_view, 5> tokens{"copy", "--level", "high", "-f", "abc"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));
  REQUIRE_FALSE(state.failed());

  etcli::result_storage<tree, copy> storage{};
  etcli::result_storage<tree, root> root_storage{};
  auto const                        positional_failure = etcli::result_from<tree, copy>(state, storage);
  auto const                        option_failure     = etcli::result_from<tree, root>(state, root_storage);
  REQUIRE(positional_failure.error().positional_index_ == 0);
  REQUIRE(positional_failure.error().token_index_ == 4);
  REQUIRE(option_failure.error().option_index_ == 0);
  REQUIRE(option_failure.error().command_index_ == root);
  REQUIRE(option_failure.error().token_index_ == 1);
}

TEST_CASE("an append option over its storage fails instead of truncating", "[results][result-from][error]") {
  std::array<std::string_view, 6> tokens{"--tag", "a", "--tag", "b", "--tag", "c"};
  auto const                      state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens));
  REQUIRE_FALSE(state.failed());

  etcli::result_storage<tree, root, 2> small{};
  auto const                           result = etcli::result_from<tree, root>(state, small);
  REQUIRE(result.error().category_ == etcli::option_action_error_category::capacity_exceeded);
  REQUIRE(result.error().option_index_ == 1);
  REQUIRE(result.error().required_capacity_ == 3);
  REQUIRE(result.error().available_capacity_ == 2);

  etcli::result_storage<tree, root, 3> exact{};
  auto const                           fits = etcli::result_from<tree, root>(state, exact);
  REQUIRE(std::get<1>(*fits).size() == 3);
}

TEST_CASE("a count option's field is a uint64", "[results][result-from]") {
  static_assert(result_satisfies<root>(std::array<std::string_view, 3>{"-v", "-vv", "--verbose"},
                                       [](root_result const& result) { return std::get<2>(result) == 4; }));
  SUCCEED("compile-time only");
}

// --- declared defaults are checked (SPEC-VAL-8, SPEC-OPT-12) ------------------

namespace {

template <etcli::option_action Action, bool Negatable, std::string_view const& Default>
consteval auto flag_defaults_ok() -> bool {
  return etcli::coherent_defaults(etcli::cmd({
      .name_    = "tool",
      .summary_ = "Default fixture",
      .options_ = etcli::options(etcli::opt({.long_name_     = "--x",
                                             .value_         = etcli::value_kind::boolean,
                                             .action_        = Action,
                                             .negatable_     = Negatable,
                                             .default_value_ = Default})),
  }));
}

constexpr std::string_view on  = "true";
constexpr std::string_view off = "false";

consteval auto option_default_ok(etcli::value_kind kind, std::string_view text) -> bool {
  return etcli::coherent_defaults(etcli::cmd({
      .name_    = "tool",
      .summary_ = "Default fixture",
      .options_ = etcli::options(
          etcli::opt({.long_name_ = "--x", .value_ = kind, .action_ = etcli::option_action::set, .default_value_ = text})),
  }));
}

consteval auto positional_default_ok(bool required, std::size_t maximum, std::string_view text) -> bool {
  return etcli::coherent_defaults(etcli::cmd({
      .name_        = "tool",
      .summary_     = "Default fixture",
      .positionals_ = etcli::positionals(etcli::pos({.name_          = "x",
                                                     .value_         = etcli::value_kind::signed_integer,
                                                     .required_      = required,
                                                     .maximum_count_ = maximum,
                                                     .default_value_ = text})),
  }));
}

} // namespace

TEST_CASE("only a negatable set_true option may default to true", "[results][validation]") {
  using etcli::option_action;
  // A negatable flag may be on by default, so `--no-x` turns it off ...
  static_assert(flag_defaults_ok<option_action::set_true, true, on>());
  // ... and nothing else on set_true, set_false or count takes a default.
  static_assert(!flag_defaults_ok<option_action::set_true, true, off>());
  static_assert(!flag_defaults_ok<option_action::set_true, false, on>());
  static_assert(!flag_defaults_ok<option_action::set_true, false, off>());
  static_assert(!flag_defaults_ok<option_action::set_false, false, on>());
  static_assert(!flag_defaults_ok<option_action::count, false, on>());
  // A boolean `set` option takes either value.
  static_assert(flag_defaults_ok<option_action::set, false, on>());
  static_assert(flag_defaults_ok<option_action::set, true, off>());
  SUCCEED("compile-time only");
}

TEST_CASE("a default must convert as its kind says", "[results][validation]") {
  using etcli::value_kind;
  static_assert(option_default_ok(value_kind::signed_integer, "-4"));
  static_assert(!option_default_ok(value_kind::signed_integer, "four"));
  static_assert(!option_default_ok(value_kind::signed_integer, "99999999999999999999"));
  static_assert(option_default_ok(value_kind::unsigned_integer, "4"));
  static_assert(!option_default_ok(value_kind::unsigned_integer, "-4"));
  static_assert(option_default_ok(value_kind::floating, "-.5e-3"));
  static_assert(option_default_ok(value_kind::floating, "2."));
  static_assert(!option_default_ok(value_kind::floating, "1e"));
  static_assert(!option_default_ok(value_kind::floating, "nan"));
  static_assert(!option_default_ok(value_kind::floating, "0x1p3"));
  static_assert(option_default_ok(value_kind::boolean, "false"));
  static_assert(!option_default_ok(value_kind::boolean, "yes"));
  static_assert(option_default_ok(value_kind::text, "anything"));
  SUCCEED("compile-time only");
}

TEST_CASE("a positional default belongs to an optional, single-valued positional", "[results][validation]") {
  static_assert(positional_default_ok(false, 1, "5"));
  static_assert(!positional_default_ok(true, 1, "5"));
  static_assert(!positional_default_ok(false, 2, "5"));
  static_assert(!positional_default_ok(false, 1, "five"));
  SUCCEED("compile-time only");
}
