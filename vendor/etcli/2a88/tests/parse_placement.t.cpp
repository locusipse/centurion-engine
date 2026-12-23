// @file parse_placement.t.cpp
// @brief Unit tests for how `parse` reads a command line (parity step 2).
//
// Command words and options anywhere before `--`, a bare boolean option as a
// flag, the help outcome, the choice check with its suggestion, `--no-<name>`
// only where accepted, and the usage line. One tree serves the cases and whole
// parses run under `static_assert`, so none of this depends on anything but
// constant evaluation. A few cases also run at run time where a plain failure
// message helps.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// Commands, pre-order: 0 tool, 1 copy (alias cp), 2 deploy, 3 group, 4 add.
// tool options: 0 --verbose/-v, 1 --profile/-p, 2 --color (negatable),
//   3 --plain, 4 --format (json|text), 5 --switch (explicit set), 6 --count/-n,
//   7 --no-plain (a declared option that merely looks like a negation).
// copy options: 0 --force/-f, 1 --out. copy positionals: 0 source (up to 4).
// deploy options: 0 --env (required). deploy positionals: 0 target.
// add positionals: 0 name, 1 kind (file|dir, optional).
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Placement fixture",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--verbose", .short_name_ = 'v', .description_ = "More output"}),
                               etcli::opt({.long_name_ = "--profile", .short_name_ = 'p', .value_ = etcli::value_kind::text}),
                               etcli::opt({.long_name_ = "--color", .negatable_ = true}), etcli::opt({.long_name_ = "--plain"}),
                               etcli::opt({.long_name_  = "--format",
                                           .value_      = etcli::value_kind::choice,
                                           .completion_ = etcli::choice_completion("json", "text")}),
                               etcli::opt({.long_name_ = "--switch", .action_ = etcli::option_action::set}),
                               etcli::opt({.long_name_ = "--count", .short_name_ = 'n', .action_ = etcli::option_action::count}),
                               etcli::opt({.long_name_ = "--no-plain"})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({
            .name_        = "copy",
            .summary_     = "Copy files",
            .aliases_     = etcli::command_aliases("cp"),
            .options_     = etcli::options(etcli::opt({.long_name_ = "--force", .short_name_ = 'f'}),
                                           etcli::opt({.long_name_ = "--out", .value_ = etcli::value_kind::text})),
            .positionals_ = etcli::positionals(etcli::pos({.name_ = "source", .required_ = false, .maximum_count_ = 4})),
        }),
        etcli::cmd({
            .name_    = "deploy",
            .summary_ = "Deploy a target",
            .options_ = etcli::options(etcli::opt({.long_name_ = "--env", .value_ = etcli::value_kind::text, .required_ = true})),
            .positionals_ = etcli::positionals(etcli::pos({.name_ = "target"})),
        }),
        etcli::cmd({
            .name_        = "group",
            .summary_     = "A group",
            .subcommands_ = etcli::subcommands(etcli::cmd({
                .name_        = "add",
                .summary_     = "Add one",
                .positionals_ = etcli::positionals(etcli::pos({.name_ = "name"}),
                                                   etcli::pos({.name_       = "kind",
                                                               .value_      = etcli::value_kind::choice,
                                                               .required_   = false,
                                                               .completion_ = etcli::choice_completion("file", "dir")})),
            })),
        })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root   = 0;
constexpr std::size_t copy   = 1;
constexpr std::size_t deploy = 2;
constexpr std::size_t group  = 3;
constexpr std::size_t add    = 4;

constexpr std::size_t verbose_opt = 0;
constexpr std::size_t profile_opt = 1;
constexpr std::size_t color_opt   = 2;
constexpr std::size_t plain_opt   = 3;
constexpr std::size_t format_opt  = 4;
constexpr std::size_t switch_opt  = 5;
constexpr std::size_t count_opt   = 6;
constexpr std::size_t no_plain    = 7;

constexpr std::size_t force_opt = 0;
constexpr std::size_t out_opt   = 1;

// Parse a token list (no program name) and hand the state to a predicate, all at
// compile time.
template <auto const& Tree = tree, std::size_t N, typename Check>
consteval auto parsed(std::string_view const (&tokens)[N], Check check) -> bool {
  auto const state = etcli::parse<Tree>(etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{tokens}));
  return check(state);
}

template <std::size_t N>
auto run(std::array<std::string_view, N> const& tokens) {
  return etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(std::span<std::string_view const>{tokens}));
}

template <auto const& Tree = tree>
consteval auto page(std::size_t command, std::string_view expected) -> bool {
  std::array<char, 1024> buffer{};
  etcli::text_sink       sink{buffer};
  etcli::render_help(Tree, command, sink);
  return sink.view() == expected;
}

template <auto const& Tree = tree>
consteval auto usage(std::size_t command, std::string_view expected) -> bool {
  std::array<char, 256> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_usage(Tree, command, sink);
  return sink.view() == expected;
}

template <auto const& Tree = tree, typename State>
constexpr auto error_line(State const& state) -> std::array<char, 160> {
  std::array<char, 160> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_parse_error(Tree, state.error(), sink);
  return buffer;
}

template <auto const& Tree = tree, typename State>
constexpr auto error_text(State const& state, std::array<char, 160>& storage) -> std::string_view {
  storage = error_line<Tree>(state);
  return std::string_view{storage.data()};
}

// --- an option with no action ------------------------------------------------

TEST_CASE("an option with no action gets the one its kind implies", "[placement][declaration]") {
  static_assert(etcli::opt({.long_name_ = "--x"}).action_ == etcli::option_action::set_true);
  static_assert(etcli::opt({.long_name_ = "--x", .value_ = etcli::value_kind::text}).action_ == etcli::option_action::set);
  static_assert(etcli::opt({.long_name_ = "--x", .value_ = etcli::value_kind::signed_integer}).action_ ==
                etcli::option_action::set);
  // An explicit `set` on a boolean option is kept: it takes a separate value.
  static_assert(etcli::opt({.long_name_ = "--x", .action_ = etcli::option_action::set}).action_ == etcli::option_action::set);
  static_assert(tree.nodes_[root].options_[verbose_opt].action_ == etcli::option_action::set_true);
  static_assert(tree.nodes_[root].options_[switch_opt].action_ == etcli::option_action::set);

  SUCCEED("compile-time only");
}

// An option node written by hand, without `opt` or `options`, keeps the default
// action `automatic`; it is read as the action its kind implies, everywhere.
// `declared` is the same tree built through `opt`.
constexpr auto declared = etcli::cmd({
    .name_    = "hand",
    .summary_ = "Hand-built options",
    .options_ = etcli::options(etcli::opt({.long_name_ = "--x", .negatable_ = true}),
                               etcli::opt({.long_name_ = "--name", .value_ = etcli::value_kind::text}),
                               etcli::opt({.long_name_ = "--limit", .value_ = etcli::value_kind::signed_integer})),
});

constexpr auto hand_built = [] {
  auto node = declared;
  // Aggregate initialization: no `action_`, so it stays `automatic`.
  node.nodes_[0].options_[0] = etcli::option_node<>{.long_name_ = "--x", .negatable_ = true};
  node.nodes_[0].options_[1] = etcli::option_node<>{.long_name_ = "--name", .value_ = etcli::value_kind::text};
  node.nodes_[0].options_[2] = etcli::option_node<>{.long_name_ = "--limit", .value_ = etcli::value_kind::signed_integer};
  return node;
}();

constexpr std::string_view hand_page = "Hand-built options\n"
                                       "\n"
                                       "Usage: hand [OPTIONS]\n"
                                       "\n"
                                       "Options:\n"
                                       "      --x, --no-x\n"
                                       "      --name <text>\n"
                                       "      --limit <int>\n";

TEST_CASE("an option node built by hand is read as the action its kind implies", "[placement][declaration]") {
  static_assert(hand_built.nodes_[0].options_[0].action_ == etcli::option_action::automatic);
  static_assert(hand_built.nodes_[0].options_[1].action_ == etcli::option_action::automatic);
  static_assert(declared.nodes_[0].options_[0].action_ == etcli::option_action::set_true);
  static_assert(etcli::effective_action(hand_built.nodes_[0].options_[0]) == etcli::option_action::set_true);
  static_assert(etcli::effective_action(hand_built.nodes_[0].options_[1]) == etcli::option_action::set);
  static_assert(etcli::effective_action(hand_built.nodes_[0].options_[2]) == etcli::option_action::set);
  // An explicit action is returned as declared, `set` on a boolean included.
  static_assert(etcli::effective_action(etcli::option_node<>{.long_name_ = "--x", .action_ = etcli::option_action::set}) ==
                etcli::option_action::set);
  static_assert(etcli::effective_action(etcli::option_node<>{.long_name_ = "--x", .action_ = etcli::option_action::count}) ==
                etcli::option_action::count);

  // `valid` accepts the tree: the actions, the negation and the defaults.
  static_assert(etcli::coherent_actions(hand_built));
  static_assert(etcli::coherent_defaults(hand_built));
  static_assert(etcli::valid(hand_built));

  // Result field types match the `opt`-built tree's.
  static_assert(std::same_as<etcli::option_result_type<hand_built, 0, 0>, bool>);
  static_assert(std::same_as<etcli::option_result_type<hand_built, 0, 1>, std::string_view>);
  static_assert(std::same_as<etcli::option_result_type<hand_built, 0, 2>, std::int64_t>);
  static_assert(std::same_as<etcli::command_result<hand_built, 0>, etcli::command_result<declared, 0>>);

  // Help renders the same page.
  static_assert(page<hand_built>(0, hand_page));
  static_assert(page<declared>(0, hand_page));
  SUCCEED("compile-time only");
}

TEST_CASE("a hand-built boolean option parses as a flag and the others take a value", "[placement][parse][boolean]") {
  // Boolean: `--x`, `--x=true`, `--x=false` and `--no-x`.
  static_assert(parsed<hand_built>({"--x"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<hand_built, 0, 0>(state.options().occurrences());
    return !state.failed() && applied && applied->value() && applied->present();
  }));
  static_assert(parsed<hand_built>({"--x=false"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<hand_built, 0, 0>(state.options().occurrences());
    return !state.failed() && applied && !applied->value() && applied->present();
  }));
  static_assert(parsed<hand_built>({"--x=true"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<hand_built, 0, 0>(state.options().occurrences());
    return !state.failed() && applied && applied->value();
  }));
  static_assert(parsed<hand_built>({"--no-x"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<hand_built, 0, 0>(state.options().occurrences());
    return !state.failed() && applied && !applied->value() && applied->present();
  }));
  static_assert(parsed<hand_built>({"--x=maybe"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unexpected_option_value;
  }));
  // Non-boolean: `set`, with `--name v`, `--limit=7` and a missing value.
  static_assert(parsed<hand_built>({"--name", "v", "--limit=7"}, [](auto const& state) {
    auto const name  = etcli::apply_option_action<hand_built, 0, 1>(state.options().occurrences());
    auto const limit = etcli::apply_option_action<hand_built, 0, 2>(state.options().occurrences());
    return !state.failed() && name && name->value() == "v" && limit && limit->value() == 7;
  }));
  static_assert(parsed<hand_built>({"--name"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::missing_option_value;
  }));
  SUCCEED("compile-time only");
}

// --- placement ----------------------------------------------------------------

TEST_CASE("command words and options stand anywhere before `--`", "[placement][parse]") {
  // The acceptance example: `tool -v copy a.txt --force`.
  static_assert(parsed({"-v", "copy", "a.txt", "--force"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.option_present(root, verbose_opt) &&
           state.option_present(copy, force_opt) && state.positional_count(0) == 1 && state.positional_value(0) == "a.txt" &&
           state.path().size() == 2 && state.path()[1].view() == "copy";
  }));
  // Inherited options after the command word; an option of the command before it.
  static_assert(parsed({"copy", "-v", "a.txt"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.option_present(root, verbose_opt) &&
           state.positional_value(0) == "a.txt";
  }));
  static_assert(parsed({"--force", "copy", "a.txt"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.option_present(copy, force_opt) &&
           state.positional_count(0) == 1;
  }));
  // An alias selects the same command and the path holds the canonical name.
  static_assert(parsed({"cp", "a", "b"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.path()[1].view() == "copy" && state.positional_count(0) == 2;
  }));
  // A word that is no command stays a positional of the command found later.
  static_assert(parsed({"foo", "copy", "a.txt"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.positional_count(0) == 2 &&
           state.positional_value(0, 0) == "foo" && state.positional_value(0, 1) == "a.txt";
  }));
  // Nested commands, with a value-taking option between them.
  static_assert(parsed({"group", "-p", "x", "add", "n"}, [](auto const& state) {
    return !state.failed() && state.command_index() == add && state.option_value(root, profile_opt) == "x" &&
           state.positional_value(0) == "n";
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("an option's value is never read as a command word while the path resolves", "[placement][parse]") {
  // `--profile` belongs to the root, which is on the path: it takes `copy`.
  static_assert(parsed({"--profile", "copy", "copy", "a.txt"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.option_value(root, profile_opt) == "copy" &&
           state.positional_value(0) == "a.txt";
  }));
  // `--out` belongs to `copy`, which is not on the path yet when it is met: it is
  // read as a flag then, `copy` becomes the command word, and `--out` then finds
  // the next token as its value.
  static_assert(parsed({"--out", "copy", "a"}, [](auto const& state) {
    return !state.failed() && state.command_index() == copy && state.option_value(copy, out_opt) == "a" &&
           !state.positional_present(0);
  }));
  // The command word is taken out of the tail, so `--out` has nothing after it.
  static_assert(parsed({"--out", "copy"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::missing_option_value;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("after `--` every token is a positional", "[placement][parse]") {
  static_assert(parsed({"copy", "--", "--force", "-v", "add", "copy"}, [](auto const& state) {
    return !state.failed() && state.terminated() && state.command_index() == copy && !state.option_present(copy, force_opt) &&
           !state.option_present(root, verbose_opt) && state.positional_count(0) == 4 &&
           state.positional_value(0, 0) == "--force" && state.positional_value(0, 2) == "add";
  }));
  // A command word after `--` is not one: `tool -- copy` has a stray positional
  // where no positional is declared.
  static_assert(parsed({"--", "copy"}, [](auto const& state) {
    return state.command_index() == root && state.error().category() == etcli::parse_error_category::too_many_positionals &&
           state.error().token_index() == 1;
  }));
  // `--` as an option's value is its value, not a terminator.
  static_assert(parsed({"--profile", "--", "copy"}, [](auto const& state) {
    return !state.terminated() && state.option_value(root, profile_opt) == "--" && state.command_index() == copy;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("an unknown word in command position is reported wherever it stands", "[placement][parse][error]") {
  static_assert(parsed({"foo"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_command && state.error().token() == "foo" &&
           state.error().token_index() == 0;
  }));
  static_assert(parsed({"-v", "foo"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_command && state.error().token_index() == 1;
  }));
  static_assert(parsed({"group", "foo"}, [](auto const& state) {
    return state.command_index() == group && state.error().category() == etcli::parse_error_category::unknown_command &&
           state.error().command_index() == group;
  }));
  SUCCEED("compile-time only");
}

// --- a boolean option is a flag -----------------------------------------------

TEST_CASE("a bare boolean option takes no value and accepts =true and =false", "[placement][boolean]") {
  static_assert(parsed({"--verbose"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, verbose_opt>(state.options().occurrences());
    return !state.failed() && applied && applied->value() && applied->present();
  }));
  static_assert(parsed({"--verbose=true"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, verbose_opt>(state.options().occurrences());
    return !state.failed() && applied && applied->value() && applied->present();
  }));
  static_assert(parsed({"--verbose=false"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, verbose_opt>(state.options().occurrences());
    return !state.failed() && applied && !applied->value() && applied->present() && state.option_present(root, verbose_opt);
  }));
  // The last one wins.
  static_assert(parsed({"--verbose=false", "-v"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, verbose_opt>(state.options().occurrences());
    return applied && applied->value() && applied->count() == 2;
  }));
  // Any other text is an error, and `=` with nothing is not `=true`.
  static_assert(parsed({"--verbose=yes"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unexpected_option_value &&
           state.error().option_index() == verbose_opt;
  }));
  static_assert(parsed({"--verbose="}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unexpected_option_value;
  }));
  // A count option takes no value at all.
  static_assert(parsed({"--count=true"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unexpected_option_value &&
           state.error().option_index() == count_opt;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("`--x true` leaves `true` as a positional", "[placement][boolean]") {
  static_assert(parsed({"copy", "--force", "true"}, [](auto const& state) {
    return !state.failed() && state.option_present(copy, force_opt) && state.positional_count(0) == 1 &&
           state.positional_value(0) == "true";
  }));
  // With an explicit `set`, a boolean option takes the next token as its value.
  static_assert(parsed({"--switch", "true"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, switch_opt>(state.options().occurrences());
    return !state.failed() && applied && applied->value() && state.option_value(root, switch_opt) == "true";
  }));
  static_assert(parsed({"--switch"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::missing_option_value;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("a generated negation is accepted only where the option is negatable", "[placement][boolean][negation]") {
  static_assert(parsed({"--no-color"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, color_opt>(state.options().occurrences());
    return !state.failed() && applied && !applied->value() && applied->present();
  }));
  static_assert(parsed({"--color", "--no-color"}, [](auto const& state) {
    auto const applied = etcli::apply_option_action<tree, root, color_opt>(state.options().occurrences());
    return applied && !applied->value() && applied->count() == 2;
  }));
  static_assert(parsed({"--no-color=x"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unexpected_option_value;
  }));
  // `--verbose` is not negatable: `--no-verbose` is an unknown option.
  static_assert(parsed({"--no-verbose"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_long_option &&
           state.error().token() == "--no-verbose";
  }));
  // And the name is not reserved: a declared `--no-plain` beside the
  // non-negatable `--plain` is valid, and is that option.
  static_assert(parsed({"--no-plain"}, [](auto const& state) {
    return !state.failed() && state.option_present(root, no_plain) && !state.option_present(root, plain_opt);
  }));
  // A negatable option does reserve it.
  static constexpr auto clash = etcli::cmd({.name_    = "tool",
                                            .options_ = etcli::options(etcli::opt({.long_name_ = "--color", .negatable_ = true}),
                                                                       etcli::opt({.long_name_ = "--no-color"}))});
  static_assert(!etcli::distinct_generated_names(clash));
  SUCCEED("compile-time only");
}

// --- help ---------------------------------------------------------------------

TEST_CASE("the help tokens end the parse with a help outcome", "[placement][help]") {
  static_assert(parsed({"copy", "-h"}, [](auto const& state) {
    return state.help_requested() && !state.failed() && state.command_index() == copy && state.path()[1].view() == "copy";
  }));
  static_assert(parsed({"copy", "--help"}, [](auto const& state) {
    return state.help_requested() && !state.failed() && state.command_index() == copy;
  }));
  // Nothing after the token is read.
  static_assert(parsed({"copy", "-h", "--bogus"}, [](auto const& state) { return state.help_requested() && !state.failed(); }));
  // No postcondition is checked: `deploy` needs `--env` and a target.
  static_assert(parsed({"deploy", "--help"}, [](auto const& state) {
    return state.help_requested() && !state.failed() && state.command_index() == deploy;
  }));
  // The command is the one selected up to the token.
  static_assert(
      parsed({"--help", "copy"}, [](auto const& state) { return state.help_requested() && state.command_index() == root; }));
  // An error met before the token is the outcome; help only wins over what follows.
  static_assert(parsed({"--bogus", "-h"}, [](auto const& state) {
    return !state.help_requested() && state.error().category() == etcli::parse_error_category::unknown_long_option;
  }));
  // An option's value is a value, even when it spells `--help`.
  static_assert(parsed({"--profile", "--help"}, [](auto const& state) {
    return !state.help_requested() && !state.failed() && state.option_value(root, profile_opt) == "--help";
  }));
  // After `--` both are positionals.
  static_assert(parsed({"copy", "--", "--help", "-h"}, [](auto const& state) {
    return !state.help_requested() && !state.failed() && state.positional_count(0) == 2 && state.positional_value(0, 1) == "-h";
  }));
  // `-h` is a token of its own, not a cluster letter.
  static_assert(parsed({"-vh"}, [](auto const& state) {
    return !state.help_requested() && state.error().category() == etcli::parse_error_category::unknown_short_option &&
           state.error().short_name() == 'h';
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("the help names are reserved", "[placement][help][validation]") {
  static constexpr auto long_name =
      etcli::cmd({.name_ = "tool", .options_ = etcli::options(etcli::opt({.long_name_ = "--help"}))});
  static constexpr auto short_name =
      etcli::cmd({.name_ = "tool", .options_ = etcli::options(etcli::opt({.long_name_ = "--halt", .short_name_ = 'h'}))});
  static constexpr auto alias = etcli::cmd(
      {.name_    = "tool",
       .options_ = etcli::options(etcli::opt({.long_name_ = "--usage", .aliases_ = etcli::option_aliases("--help")}))});
  static_assert(!etcli::unreserved_names(long_name) && !etcli::valid(long_name));
  static_assert(!etcli::unreserved_names(short_name) && !etcli::valid(short_name));
  static_assert(!etcli::unreserved_names(alias) && !etcli::valid(alias));
  static_assert(etcli::unreserved_names(tree));
  SUCCEED("compile-time only");
}

// --- choice membership --------------------------------------------------------

TEST_CASE("a choice option's value is checked as it is read", "[placement][choice]") {
  static_assert(parsed({"--format", "json"}, [](auto const& state) { return !state.failed(); }));
  static_assert(parsed({"--format", "jsn"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice && state.error().token() == "jsn" &&
           state.error().token_index() == 1 && state.error().command_index() == root &&
           state.error().option_index() == format_opt && state.error().suggestion_index() == 0;
  }));
  static_assert(parsed({"--format=txt"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice && state.error().suggestion_index() == 1;
  }));
  // Nothing within edit distance 2: no suggestion. Distance 2 still suggests;
  // distance 3 does not.
  static_assert(parsed({"--format", "xml"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice &&
           state.error().suggestion_index() == etcli::npos;
  }));
  static_assert(parsed({"--format", "xjsony"}, [](auto const& state) { return state.error().suggestion_index() == 0; }));
  static_assert(
      parsed({"--format", "xjsonyy"}, [](auto const& state) { return state.error().suggestion_index() == etcli::npos; }));
  // Matching is exact: a candidate in another case is not a member.
  static_assert(parsed({"--format", "JSON"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice;
  }));
  // It is the first error in token order.
  static_assert(parsed({"--format", "jsn", "--bogus"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice;
  }));
  SUCCEED("compile-time only");
}

TEST_CASE("a choice positional's value is checked too", "[placement][choice]") {
  static_assert(parsed({"group", "add", "n", "file"}, [](auto const& state) { return !state.failed(); }));
  static_assert(parsed({"group", "add", "n", "fle"}, [](auto const& state) {
    return state.error().category() == etcli::parse_error_category::unknown_choice && state.error().token() == "fle" &&
           state.error().token_index() == 3 && state.error().command_index() == add && state.error().positional_index() == 1 &&
           state.error().option_index() == etcli::npos && state.error().suggestion_index() == 0 && state.positional_count(1) == 1;
  }));
  static_assert(parsed({"group", "add", "n", "dri"}, [](auto const& state) { return state.error().suggestion_index() == 1; }));
  SUCCEED("compile-time only");
}

TEST_CASE("an unknown choice renders its category and the nearest candidate", "[placement][choice][render]") {
  std::array<char, 160> storage{};
  {
    auto const state = run(std::array<std::string_view, 2>{"--format", "jsn"});
    REQUIRE(error_text(state, storage) == "error: unrecognized choice value 'jsn'; did you mean 'json'?");
  }
  {
    auto const state = run(std::array<std::string_view, 2>{"--format", "xml"});
    REQUIRE(error_text(state, storage) == "error: unrecognized choice value 'xml'");
  }
  {
    auto const state = run(std::array<std::string_view, 4>{"group", "add", "n", "dri"});
    REQUIRE(error_text(state, storage) == "error: unrecognized choice value 'dri'; did you mean 'dir'?");
  }
  REQUIRE(etcli::parse_error_text(etcli::parse_error_category::unknown_choice) == "unrecognized choice value");
}

// --- help and usage text ------------------------------------------------------

TEST_CASE("help lists the negation of a negatable option and a placeholder for a boolean that takes a value",
          "[placement][render]") {
  static_assert(page(root, "Placement fixture\n"
                           "\n"
                           "Usage: tool [OPTIONS] <command>\n"
                           "\n"
                           "Options:\n"
                           "  -v, --verbose             More output\n"
                           "  -p, --profile <text>\n"
                           "      --color, --no-color\n"
                           "      --plain\n"
                           "      --format <json|text>\n"
                           "      --switch <bool>\n"
                           "  -n, --count\n"
                           "      --no-plain\n"
                           "\n"
                           "Commands:\n"
                           "  copy, cp                  Copy files\n"
                           "  deploy                    Deploy a target\n"
                           "  group                     A group\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("a subcommand with only inherited options has [OPTIONS] in its usage line", "[placement][render]") {
  // `group` declares no option of its own; the root's are inherited.
  static_assert(usage(group, "Usage: tool group [OPTIONS] <command>"));
  static_assert(usage(add, "Usage: tool group add [OPTIONS] <name> [kind]"));
  // With nothing declared anywhere, there is no [OPTIONS].
  static constexpr auto bare = etcli::cmd({.name_ = "bare", .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "ping"}))});
  static_assert(usage<bare>(1, "Usage: bare ping"));
  // A hidden inherited option is not shown, so it does not count either.
  static constexpr auto hidden =
      etcli::cmd({.name_    = "hid",
                  .options_ = etcli::options(etcli::opt({.long_name_ = "--secret", .visibility_ = etcli::visibility::hidden})),
                  .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "child"}))});
  static_assert(usage<hidden>(1, "Usage: hid child"));
  SUCCEED("compile-time only");
}

// --- the staged functions -----------------------------------------------------

TEST_CASE("the staged functions read a prefix; parse reads the whole stream", "[placement][stages]") {
  // `select_command` takes command words from the front only: `-v` stops it at
  // the root, where `parse` goes on to find `copy`.
  std::array<std::string_view, 3> tokens{"-v", "copy", "a"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor          staged{arguments};
  auto const                      selection = etcli::select_command<tree>(staged);
  REQUIRE(selection.index() == root);
  REQUIRE(selection.stop() == etcli::selection_stop::non_command_token);
  REQUIRE(staged.index() == 0);

  auto const state = etcli::parse<tree>(arguments);
  REQUIRE(state.command_index() == copy);

  // The staged option reader shares the whole option grammar: the same help
  // token, the same boolean forms, the same choice check.
  std::array<std::string_view, 3> help_tokens{"--verbose=false", "--help", "--bogus"};
  auto const                      help_arguments = etcli::borrowed_arguments::from_arguments(help_tokens);
  etcli::argument_cursor          cursor{help_arguments};
  auto const                      options = etcli::parse_options<tree>(root, cursor);
  REQUIRE(options.help_requested());
  REQUIRE_FALSE(options.has_error());
  REQUIRE(options.size() == 1);
  REQUIRE(options[0].value() == "false");
  REQUIRE(cursor.index() == 2);

  std::array<std::string_view, 2> choice_tokens{"--format", "jsn"};
  auto const                      choice_arguments = etcli::borrowed_arguments::from_arguments(choice_tokens);
  etcli::argument_cursor          choice_cursor{choice_arguments};
  auto const                      choice_options = etcli::parse_options<tree>(root, choice_cursor);
  REQUIRE(choice_options.error().kind() == etcli::option_error_kind::unknown_choice);
  REQUIRE(choice_options.error().suggestion_index_ == 0);

  // The staged positional assignment checks a choice positional the same way.
  std::array<std::string_view, 2> positional_tokens{"n", "dri"};
  auto const                      positional_arguments = etcli::borrowed_arguments::from_arguments(positional_tokens);
  etcli::argument_cursor          positional_cursor{positional_arguments};
  auto const                      positionals = etcli::parse_positionals<tree>(add, positional_cursor);
  REQUIRE(positionals.error().kind() == etcli::positional_error_kind::unknown_choice);
  REQUIRE(positionals.error().positional_index() == 1);
  REQUIRE(positionals.error().suggestion_index_ == 1);
  REQUIRE(positionals.size() == 2);
}

// --- the positional store ------------------------------------------------------

TEST_CASE("plain tokens past the positional store are a capacity error, not lost", "[placement][capacity]") {
  std::array<std::string_view, 5> tokens{"copy", "a", "b", "c", "d"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor          cursor{arguments};
  auto const                      state = etcli::parse<tree, 8, 32, 2>(cursor);
  REQUIRE(state.error().category() == etcli::parse_error_category::capacity_exceeded);
  REQUIRE(state.error().token() == "c");
  REQUIRE(state.error().token_index() == 3);
  REQUIRE(state.positionals().size() == 2);

  // Where nothing declared takes them, the first extra is the failure.
  std::array<std::string_view, 3> extras{"group", "add", "n"};
  auto const                      more_arguments = etcli::borrowed_arguments::from_arguments(extras);
  etcli::argument_cursor          more_cursor{more_arguments};
  auto const                      fits = etcli::parse<tree, 8, 32, 1>(more_cursor);
  REQUIRE_FALSE(fits.failed());
}

} // namespace
