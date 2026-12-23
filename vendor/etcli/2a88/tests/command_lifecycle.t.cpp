// @file command_lifecycle.t.cpp
// @brief Unit tests for hidden and deprecated commands, deprecation text, the
// `(env: NAME)` annotation, the validation rules that go with them, and the
// suggestions an unknown command or option gets (parity step 4a).
//
// Pages and error lines are compared whole under `static_assert`, as in
// render.t.cpp: a change to the wording or the layout of a deprecation, or of a
// "did you mean", has to be re-approved by editing an expectation here.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// Pre-order indices: 0 tool, 1 copy, 2 legacy, 3 older, 4 secret, 5 group,
// 6 group inner.
// Root options: 0 --force (-f), 1 --config (-c, env TOOL_CONFIG), 2 --secret
// (hidden), 3 --stale (deprecated, replacement and message), 4 --old
// (deprecated, no text). copy has --dry-run.
constexpr auto tree = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Does a thing",
    .options_ =
        etcli::options(etcli::opt({.long_name_   = "--force",
                                   .short_name_  = 'f',
                                   .description_ = "Overwrite",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true}),
                       etcli::opt({.long_name_   = "--config",
                                   .short_name_  = 'c',
                                   .description_ = "Config file",
                                   .value_       = etcli::value_kind::text,
                                   .action_      = etcli::option_action::set,
                                   .environment_ = "TOOL_CONFIG"}),
                       etcli::opt({.long_name_ = "--secret", .visibility_ = etcli::visibility::hidden}),
                       etcli::opt({.long_name_   = "--stale",
                                   .description_ = "Legacy switch",
                                   .visibility_  = etcli::visibility::deprecated,
                                   .deprecation_ = etcli::deprecation{.replacement_ = "--fresh", .message_ = "removed in 2.0"}}),
                       etcli::opt({.long_name_ = "--old", .visibility_ = etcli::visibility::deprecated})),
    .subcommands_ = etcli::subcommands(
        etcli::cmd({.name_    = "copy",
                    .summary_ = "Copy files",
                    .aliases_ = etcli::command_aliases("cp"),
                    .options_ = etcli::options(etcli::opt({.long_name_ = "--dry-run"}))}),
        etcli::cmd({.name_        = "legacy",
                    .summary_     = "Old copy",
                    .visibility_  = etcli::visibility::deprecated,
                    .deprecation_ = etcli::deprecation{.replacement_ = "copy", .message_ = "removed in 2.0"}}),
        etcli::cmd({.name_ = "older", .summary_ = "Older", .visibility_ = etcli::visibility::deprecated}),
        etcli::cmd({.name_ = "secret", .summary_ = "Internal", .visibility_ = etcli::visibility::hidden}),
        etcli::cmd({.name_        = "group",
                    .summary_     = "Grouped",
                    .subcommands_ = etcli::subcommands(etcli::cmd({.name_       = "inner",
                                                                   .summary_    = "Internal inner",
                                                                   .aliases_    = etcli::command_aliases("in"),
                                                                   .visibility_ = etcli::visibility::hidden}))})),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index   = 0;
constexpr std::size_t copy_index   = 1;
constexpr std::size_t secret_index = 4;
constexpr std::size_t group_index  = 5;
constexpr std::size_t inner_index  = 6;

template <auto const& Tree, std::size_t Capacity = 2048>
consteval auto help_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(Tree, command, sink);
  return sink.view() == expected;
}

template <auto const& Tree, std::size_t Capacity = 256>
consteval auto usage_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_usage(Tree, command, sink);
  return sink.view() == expected;
}

// Parse the tokens and render the error line, all in constant evaluation.
template <auto const& Tree, std::size_t Count>
consteval auto error_line_is(std::array<std::string_view, Count> const& tokens, std::string_view expected) -> bool {
  auto const            state = etcli::parse<Tree>(etcli::borrowed_arguments::from_arguments(tokens));
  std::array<char, 256> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_parse_error(Tree, state.error(), sink);
  return state.failed() && sink.view() == expected;
}

// The suggestion a parse of the tokens carries, or "none" when it did not fail.
template <auto const& Tree, std::size_t Count>
consteval auto suggestion_is(std::array<std::string_view, Count> const& tokens, std::string_view expected) -> bool {
  auto const state = etcli::parse<Tree>(etcli::borrowed_arguments::from_arguments(tokens));
  return state.failed() && state.error().suggestion() == expected;
}

template <std::size_t Count>
using tokens_of = std::array<std::string_view, Count>;

// The staged path: `select_command` over the tokens, then the unknown-command
// error built from where it stopped.
template <auto const& Tree, std::size_t Count>
constexpr auto staged_error(std::array<std::string_view, Count> const& tokens) -> etcli::parse_error {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             selection = etcli::select_command<Tree>(cursor);
  return etcli::unknown_command_error(selection, cursor);
}

template <auto const& Tree, std::size_t Count>
consteval auto staged_suggestion_is(std::array<std::string_view, Count> const& tokens, std::string_view expected) -> bool {
  auto const error = staged_error<Tree>(tokens);
  return error.category() == etcli::parse_error_category::unknown_command && error.suggestion() == expected;
}

} // namespace

// --- hidden commands ---------------------------------------------------------------

TEST_CASE("a hidden command is left out of its parent's Commands list", "[lifecycle][render]") {
  static_assert(help_is<tree>(root_index, "Does a thing\n"
                                          "\n"
                                          "Usage: tool [OPTIONS] <command>\n"
                                          "\n"
                                          "Options:\n"
                                          "  -f, --force          Overwrite\n"
                                          "  -c, --config <text>  Config file (env: TOOL_CONFIG)\n"
                                          "      --stale          Legacy switch (deprecated; use --fresh; removed in 2.0)\n"
                                          "      --old            (deprecated)\n"
                                          "\n"
                                          "Commands:\n"
                                          "  copy, cp             Copy files\n"
                                          "  legacy               Old copy (deprecated; use copy; removed in 2.0)\n"
                                          "  older                Older (deprecated)\n"
                                          "  group                Grouped\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("usage leaves out <command> when every child is hidden", "[lifecycle][render]") {
  static_assert(usage_is<tree>(root_index, "Usage: tool [OPTIONS] <command>"));
  // `group` has one child and it is hidden: nothing a reader could type from help.
  static_assert(usage_is<tree>(group_index, "Usage: tool group [OPTIONS]"));
  // A visible leaf has no children at all.
  static_assert(usage_is<tree>(copy_index, "Usage: tool copy [OPTIONS]"));
  // One visible child among hidden ones is enough.
  static constexpr auto mixed =
      etcli::cmd({.name_        = "tool",
                  .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "internal", .visibility_ = etcli::visibility::hidden}),
                                                     etcli::cmd({.name_ = "public"}))});
  static_assert(usage_is<mixed>(0, "Usage: tool <command>"));
  SUCCEED("compile-time only");
}

TEST_CASE("a hidden command is still selected by name and renders its own help", "[lifecycle][parse][render]") {
  constexpr tokens_of<1> secret{"secret"};
  constexpr auto         selected = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(secret));
  static_assert(!selected.failed());
  static_assert(selected.command_index() == secret_index);

  // Aliases of a hidden command select it too, and a hidden child of a command
  // with only hidden children is reachable.
  constexpr tokens_of<2> inner{"group", "in"};
  constexpr auto         nested = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(inner));
  static_assert(!nested.failed());
  static_assert(nested.command_index() == inner_index);

  constexpr tokens_of<2> help{"secret", "--help"};
  constexpr auto         helped = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(help));
  static_assert(helped.help_requested());
  static_assert(helped.command_index() == secret_index);

  // The hidden command's own page: its summary and usage, and what it inherits.
  static_assert(help_is<tree>(secret_index, "Internal\n"
                                            "\n"
                                            "Usage: tool secret [OPTIONS]\n"
                                            "\n"
                                            "Global options:\n"
                                            "  -f, --force          Overwrite\n"
                                            "  -c, --config <text>  Config file (env: TOOL_CONFIG)\n"
                                            "      --stale          Legacy switch (deprecated; use --fresh; removed in 2.0)\n"
                                            "      --old            (deprecated)\n"));
  SUCCEED("compile-time only");
}

// --- deprecated commands and options -----------------------------------------------

TEST_CASE("a deprecated command is listed with each part of its deprecation that is declared", "[lifecycle][render]") {
  // Replacement and message, a bare deprecation, and (below) a replacement only
  // and a message only.
  static constexpr auto forms = etcli::cmd({
      .name_ = "tool",
      .subcommands_ =
          etcli::subcommands(etcli::cmd({.name_        = "a",
                                         .summary_     = "Both",
                                         .visibility_  = etcli::visibility::deprecated,
                                         .deprecation_ = etcli::deprecation{.replacement_ = "x", .message_ = "gone soon"}}),
                             etcli::cmd({.name_        = "b",
                                         .summary_     = "Replacement",
                                         .visibility_  = etcli::visibility::deprecated,
                                         .deprecation_ = etcli::deprecation{.replacement_ = "x"}}),
                             etcli::cmd({.name_        = "c",
                                         .summary_     = "Message",
                                         .visibility_  = etcli::visibility::deprecated,
                                         .deprecation_ = etcli::deprecation{.message_ = "gone soon"}}),
                             etcli::cmd({.name_ = "d", .summary_ = "Bare", .visibility_ = etcli::visibility::deprecated}),
                             etcli::cmd({.name_ = "e", .visibility_ = etcli::visibility::deprecated})),
  });
  static_assert(etcli::valid(forms));
  static_assert(help_is<forms>(0, "Usage: tool <command>\n"
                                  "\n"
                                  "Commands:\n"
                                  "  a  Both (deprecated; use x; gone soon)\n"
                                  "  b  Replacement (deprecated; use x)\n"
                                  "  c  Message (deprecated; gone soon)\n"
                                  "  d  Bare (deprecated)\n"
                                  "  e  (deprecated)\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("a deprecated option shows its replacement and message in the same form", "[lifecycle][render]") {
  static constexpr auto forms = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_   = "--a",
                                             .description_ = "Both",
                                             .visibility_  = etcli::visibility::deprecated,
                                             .deprecation_ = etcli::deprecation{.replacement_ = "--x", .message_ = "gone soon"}}),
                                 etcli::opt({.long_name_     = "--b",
                                             .description_   = "Required too",
                                             .value_         = etcli::value_kind::text,
                                             .action_        = etcli::option_action::set,
                                             .visibility_    = etcli::visibility::deprecated,
                                             .deprecation_   = etcli::deprecation{.message_ = "gone soon"},
                                             .required_      = true,
                                             .default_value_ = "no"}),
                                 etcli::opt({.long_name_     = "--c",
                                             .value_         = etcli::value_kind::text,
                                             .action_        = etcli::option_action::set,
                                             .default_value_ = "dev",
                                             .environment_   = "TOOL_C"})),
  });
  static_assert(etcli::valid(forms));
  // After the description: required, deprecation, default, environment, in that order.
  static_assert(help_is<forms>(0, "Usage: tool [OPTIONS]\n"
                                  "\n"
                                  "Options:\n"
                                  "      --a         Both (deprecated; use --x; gone soon)\n"
                                  "      --b <text>  Required too (required) (deprecated; gone soon) (default: no)\n"
                                  "      --c <text>  (default: dev) (env: TOOL_C)\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("a tree with its own capacity profile writes the deprecation braced", "[lifecycle]") {
  constexpr etcli::capacities wide{.max_name_ = 48};
  static constexpr auto       profiled = etcli::cmd<wide>({
      .name_        = "tool",
      .subcommands_ = etcli::subcommands<wide>(
          etcli::cmd<wide>({.name_        = "old",
                            .visibility_  = etcli::visibility::deprecated,
                            .deprecation_ = {.replacement_ = "replacement text longer than thirty-two bytes"}})),
  });
  static_assert(etcli::valid(profiled));
  static_assert(profiled.nodes_[1].deprecation_.replacement_.view() == "replacement text longer than thirty-two bytes");
  static_assert(profiled.nodes_[1].deprecation_.has_text());
  static_assert(!profiled.nodes_[0].deprecation_.has_text());
  SUCCEED("compile-time only");
}

TEST_CASE("a deprecation message over max_text_ and a variable name over max_name_ are overflows, not truncations",
          "[lifecycle][validation]") {
  static constexpr auto too_long = etcli::cmd({
      .name_        = "tool",
      .subcommands_ = etcli::subcommands(
          etcli::cmd({.name_        = "old",
                      .visibility_  = etcli::visibility::deprecated,
                      .deprecation_ = etcli::deprecation{.message_ = "a message that cannot fit in thirty-two bytes"}})),
  });
  static_assert(etcli::text_overflowed(too_long));
  static_assert(!etcli::name_overflowed(too_long));
  static_assert(etcli::overflowed(too_long));
  static_assert(!etcli::valid(too_long));

  static constexpr auto long_variable = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_   = "--token",
                                             .value_       = etcli::value_kind::text,
                                             .action_      = etcli::option_action::set,
                                             .environment_ = "A_VARIABLE_NAME_THAT_CANNOT_FIT_IN_32_BYTES"})),
  });
  static_assert(etcli::name_overflowed(long_variable));
  static_assert(!etcli::text_overflowed(long_variable));
  static_assert(etcli::overflowed(long_variable));
  static_assert(!etcli::valid(long_variable));
  SUCCEED("compile-time only");
}

// --- validation --------------------------------------------------------------------

TEST_CASE("coherent_visibility rejects deprecation text on a declaration that is not deprecated", "[lifecycle][validation]") {
  static constexpr auto command_text = etcli::cmd({
      .name_        = "tool",
      .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "old", .deprecation_ = etcli::deprecation{.message_ = "x"}})),
  });
  static_assert(!etcli::coherent_visibility(command_text));
  static_assert(!etcli::valid(command_text));

  static constexpr auto hidden_command = etcli::cmd({
      .name_        = "tool",
      .subcommands_ = etcli::subcommands(etcli::cmd(
          {.name_ = "old", .visibility_ = etcli::visibility::hidden, .deprecation_ = etcli::deprecation{.replacement_ = "x"}})),
  });
  static_assert(!etcli::coherent_visibility(hidden_command));

  static constexpr auto option_text = etcli::cmd({
      .name_ = "tool",
      .options_ =
          etcli::options(etcli::opt({.long_name_ = "--old", .deprecation_ = etcli::deprecation{.replacement_ = "--new"}})),
  });
  static_assert(!etcli::coherent_visibility(option_text));

  static constexpr auto hidden_option = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_   = "--old",
                                             .visibility_  = etcli::visibility::hidden,
                                             .deprecation_ = etcli::deprecation{.message_ = "x"}})),
  });
  static_assert(!etcli::coherent_visibility(hidden_option));

  // A deprecation with no text is fine, and so is text on a deprecated one.
  static_assert(etcli::coherent_visibility(tree));
}

TEST_CASE("coherent_visibility rejects a root that is not visible", "[lifecycle][validation]") {
  static constexpr auto hidden_root     = etcli::cmd({.name_ = "tool", .visibility_ = etcli::visibility::hidden});
  static constexpr auto deprecated_root = etcli::cmd({.name_ = "tool", .visibility_ = etcli::visibility::deprecated});
  static constexpr auto visible_root    = etcli::cmd({.name_ = "tool"});
  static_assert(!etcli::coherent_visibility(hidden_root));
  static_assert(!etcli::coherent_visibility(deprecated_root));
  static_assert(etcli::coherent_visibility(visible_root));
  // The old rule still holds: a required option may not be hidden.
  static constexpr auto required_hidden = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--x", .visibility_ = etcli::visibility::hidden, .required_ = true})),
  });
  static_assert(!etcli::coherent_visibility(required_hidden));
  SUCCEED("compile-time only");
}

TEST_CASE("coherent_environment checks the name and the action", "[lifecycle][validation]") {
  static constexpr auto fine = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_   = "--a",
                                             .value_       = etcli::value_kind::text,
                                             .action_      = etcli::option_action::set,
                                             .environment_ = "TOOL_A"}),
                                 etcli::opt({.long_name_   = "--b",
                                             .value_       = etcli::value_kind::text,
                                             .action_      = etcli::option_action::append,
                                             .environment_ = "_b2"}),
                                 etcli::opt({.long_name_ = "--c", .environment_ = "tool_c"}), etcli::opt({.long_name_ = "--d"})),
  });
  static_assert(etcli::coherent_environment(fine));
  static_assert(etcli::valid(fine));

  static constexpr auto digit_first = etcli::cmd({.name_    = "tool",
                                                  .options_ = etcli::options(etcli::opt({.long_name_ = "--a",
                                                                                         .value_     = etcli::value_kind::text,
                                                                                         .action_    = etcli::option_action::set,
                                                                                         .environment_ = "1TOOL"}))});
  static constexpr auto hyphen      = etcli::cmd({.name_    = "tool",
                                                  .options_ = etcli::options(etcli::opt({.long_name_   = "--a",
                                                                                         .value_       = etcli::value_kind::text,
                                                                                         .action_      = etcli::option_action::set,
                                                                                         .environment_ = "TOOL-A"}))});
  static constexpr auto space       = etcli::cmd({.name_    = "tool",
                                                  .options_ = etcli::options(etcli::opt({.long_name_   = "--a",
                                                                                         .value_       = etcli::value_kind::text,
                                                                                         .action_      = etcli::option_action::set,
                                                                                         .environment_ = "TOOL A"}))});
  static constexpr auto counted =
      etcli::cmd({.name_    = "tool",
                  .options_ = etcli::options(
                      etcli::opt({.long_name_ = "--a", .action_ = etcli::option_action::count, .environment_ = "TOOL_A"}))});
  static constexpr auto cleared =
      etcli::cmd({.name_    = "tool",
                  .options_ = etcli::options(
                      etcli::opt({.long_name_ = "--a", .action_ = etcli::option_action::set_false, .environment_ = "TOOL_A"}))});
  static_assert(!etcli::coherent_environment(digit_first));
  static_assert(!etcli::coherent_environment(hyphen));
  static_assert(!etcli::coherent_environment(space));
  static_assert(!etcli::coherent_environment(counted));
  static_assert(!etcli::coherent_environment(cleared));
  static_assert(!etcli::valid(counted));
  SUCCEED("compile-time only");
}

// --- suggestions: unknown command --------------------------------------------------

TEST_CASE("an unknown command within distance 2 is suggested", "[lifecycle][suggestion]") {
  static_assert(error_line_is<tree>(tokens_of<1>{"cpoy"}, "error: unrecognized command 'cpoy'; did you mean 'copy'?"));
  static_assert(suggestion_is<tree>(tokens_of<1>{"cpoy"}, "copy"));
  // Distance 2: two substitutions.
  static_assert(suggestion_is<tree>(tokens_of<1>{"copz"}, "copy"));
  static_assert(suggestion_is<tree>(tokens_of<1>{"cpxx"}, "cp"));
  // The error still names the command whose children were searched.
  constexpr tokens_of<1> typo{"cpoy"};
  constexpr auto         state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(typo));
  static_assert(state.error().category() == etcli::parse_error_category::unknown_command);
  static_assert(state.error().command_index() == root_index);
  static_assert(state.error().token() == "cpoy");
  SUCCEED("compile-time only");
}

TEST_CASE("an alias can be the suggestion, and on a tie the first declared spelling wins", "[lifecycle][suggestion]") {
  // `c` is one edit from `cp` and three from `copy`.
  static_assert(suggestion_is<tree>(tokens_of<1>{"c"}, "cp"));
  // `cop` is one edit from both; the name comes before its alias.
  static_assert(suggestion_is<tree>(tokens_of<1>{"cop"}, "copy"));
  SUCCEED("compile-time only");
}

TEST_CASE("nothing is suggested beyond distance 2", "[lifecycle][suggestion]") {
  static_assert(error_line_is<tree>(tokens_of<1>{"xyzzy"}, "error: unrecognized command 'xyzzy'"));
  static_assert(suggestion_is<tree>(tokens_of<1>{"xyzzy"}, ""));
  // Three edits from `copy`.
  static_assert(suggestion_is<tree>(tokens_of<1>{"cxxxy"}, ""));
  // A token far longer than any candidate never reaches the comparison.
  static_assert(suggestion_is<tree>(tokens_of<1>{"copycopycopycopycopycopycopycopycopycopycopycopy"}, ""));
  SUCCEED("compile-time only");
}

TEST_CASE("a hidden command is never suggested, nor is its alias", "[lifecycle][suggestion]") {
  // `secrt` is one edit from the hidden `secret`; nothing visible is near it.
  static_assert(error_line_is<tree>(tokens_of<1>{"secrt"}, "error: unrecognized command 'secrt'"));
  // `inne` is one edit from the hidden `inner` and `inn` two from its hidden alias.
  static_assert(error_line_is<tree>(tokens_of<2>{"group", "inne"}, "error: unrecognized command 'inne'"));
  static_assert(suggestion_is<tree>(tokens_of<2>{"group", "inn"}, ""));
  SUCCEED("compile-time only");
}

TEST_CASE("a deprecated command is still suggested", "[lifecycle][suggestion]") {
  static_assert(suggestion_is<tree>(tokens_of<1>{"legcy"}, "legacy"));
  SUCCEED("compile-time only");
}

TEST_CASE("the staged select_command gives the same suggestion as parse", "[lifecycle][suggestion]") {
  static_assert(staged_suggestion_is<tree>(tokens_of<1>{"cpoy"}, "copy"));
  static_assert(staged_suggestion_is<tree>(tokens_of<1>{"c"}, "cp"));
  static_assert(staged_suggestion_is<tree>(tokens_of<1>{"legcy"}, "legacy"));
  // Beyond distance 2, and a hidden name: none.
  static_assert(staged_suggestion_is<tree>(tokens_of<1>{"xyzzy"}, ""));
  static_assert(staged_suggestion_is<tree>(tokens_of<1>{"secrt"}, ""));
  // The children searched are those of the command the word was read at.
  static_assert(staged_suggestion_is<tree>(tokens_of<2>{"group", "inne"}, ""));
  static_assert(staged_suggestion_is<tree>(tokens_of<2>{"group", "inn"}, ""));
  static constexpr auto nested = etcli::cmd({
      .name_        = "tool",
      .subcommands_ = etcli::subcommands(etcli::cmd(
          {.name_        = "remote",
           .subcommands_ = etcli::subcommands(etcli::cmd({.name_ = "add", .aliases_ = etcli::command_aliases("new")}))})),
  });
  static_assert(staged_suggestion_is<nested>(tokens_of<2>{"remote", "ad"}, "add"));
  static_assert(staged_suggestion_is<nested>(tokens_of<2>{"remote", "nw"}, "new"));
  static_assert(staged_suggestion_is<nested>(tokens_of<1>{"remot"}, "remote"));

  // The staged and the whole parse agree, token for token.
  static_assert(staged_error<tree>(tokens_of<1>{"cpoy"}).suggestion() ==
                etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(tokens_of<1>{"cpoy"})).error().suggestion());

  // The line the staged error renders.
  constexpr auto line = [] {
    std::array<char, 128> buffer{};
    etcli::text_sink      sink{buffer};
    etcli::render_parse_error(tree, staged_error<tree>(tokens_of<1>{"cpoy"}), sink);
    return sink.view() == "error: unrecognized command 'cpoy'; did you mean 'copy'?";
  }();
  static_assert(line);

  // Selection that consumed every token has nothing to suggest.
  static_assert(staged_error<tree>(tokens_of<1>{"copy"}).category() == etcli::parse_error_category::none);
  static_assert(staged_error<tree>(tokens_of<1>{"copy"}).suggestion().empty());
  SUCCEED("compile-time only");
}

// --- suggestions: unknown option ---------------------------------------------------

TEST_CASE("an unknown long option within distance 2 is suggested, with or without =value", "[lifecycle][suggestion]") {
  static_assert(error_line_is<tree>(tokens_of<1>{"--forse"}, "error: unrecognized option '--forse'; did you mean '--force'?"));
  static_assert(
      error_line_is<tree>(tokens_of<1>{"--forse=1"}, "error: unrecognized option '--forse=1'; did you mean '--force'?"));
  static_assert(suggestion_is<tree>(tokens_of<1>{"--forse=1"}, "--force"));
  // A deprecated option is a candidate; a hidden one is not.
  static_assert(suggestion_is<tree>(tokens_of<1>{"--olx"}, "--old"));
  static_assert(error_line_is<tree>(tokens_of<1>{"--secrt"}, "error: unrecognized option '--secrt'"));
  // Three edits away.
  static_assert(error_line_is<tree>(tokens_of<1>{"--forsake"}, "error: unrecognized option '--forsake'"));
  SUCCEED("compile-time only");
}

TEST_CASE("the options of the selected command and its ancestors are candidates, root first", "[lifecycle][suggestion]") {
  // `--dry-run` belongs to copy, `--force` to the root.
  static_assert(suggestion_is<tree>(tokens_of<2>{"copy", "--dry-rn"}, "--dry-run"));
  static_assert(suggestion_is<tree>(tokens_of<2>{"copy", "--forc"}, "--force"));
  // The root's options are not candidates for a command that is not on the path of the typo.
  static_assert(suggestion_is<tree>(tokens_of<1>{"--dry-rn"}, ""));
  SUCCEED("compile-time only");
}

TEST_CASE("an option alias can be the suggestion", "[lifecycle][suggestion]") {
  static constexpr auto aliased = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_ = "--output",
                                             .value_     = etcli::value_kind::text,
                                             .action_    = etcli::option_action::set,
                                             .aliases_   = etcli::option_aliases("--out")})),
  });
  static_assert(suggestion_is<aliased>(tokens_of<1>{"--ou"}, "--out"));
  static_assert(suggestion_is<aliased>(tokens_of<1>{"--outpu"}, "--output"));
  SUCCEED("compile-time only");
}

TEST_CASE("an unknown short option suggests a visible short form", "[lifecycle][suggestion]") {
  static_assert(error_line_is<tree>(tokens_of<1>{"-q"}, "error: unrecognized short option '-q'; did you mean '-f'?"));
  // Inside a cluster the unknown character is the one named.
  static_assert(error_line_is<tree>(tokens_of<1>{"-fq"}, "error: unrecognized short option '-q'; did you mean '-f'?"));
  static_assert(suggestion_is<tree>(tokens_of<1>{"-q"}, "-f"));
  // A declared short form of the command being run comes after the root's.
  static constexpr auto shorts =
      etcli::cmd({.name_        = "tool",
                  .subcommands_ = etcli::subcommands(etcli::cmd(
                      {.name_ = "run", .options_ = etcli::options(etcli::opt({.long_name_ = "--x", .short_name_ = 'x'}))}))});
  static_assert(suggestion_is<shorts>(tokens_of<2>{"run", "-q"}, "-x"));
  // Without any visible short form there is nothing to suggest, and a hidden one is never offered.
  static constexpr auto none = etcli::cmd({.name_ = "tool", .options_ = etcli::options(etcli::opt({.long_name_ = "--x"}))});
  static constexpr auto only_hidden =
      etcli::cmd({.name_    = "tool",
                  .options_ = etcli::options(
                      etcli::opt({.long_name_ = "--x", .short_name_ = 'x', .visibility_ = etcli::visibility::hidden}))});
  static_assert(error_line_is<none>(tokens_of<1>{"-q"}, "error: unrecognized short option '-q'"));
  static_assert(error_line_is<only_hidden>(tokens_of<1>{"-q"}, "error: unrecognized short option '-q'"));
  SUCCEED("compile-time only");
}

TEST_CASE("a suggestion is a view of the tree, and an unknown choice keeps its own index", "[lifecycle][suggestion]") {
  // The suggestion of an unknown command or long option is text of the tree, which
  // is a template argument and so outlives the parse; the error stores no copy.
  constexpr tokens_of<1> typo{"--forse"};
  constexpr auto         state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(typo));
  static_assert(state.error().suggestion() == "--force");
  static_assert(state.error().suggestion_index() == etcli::npos);

  // An unknown choice value names its candidate by index, not by text.
  static constexpr auto  choosy = etcli::cmd({
      .name_    = "tool",
      .options_ = etcli::options(etcli::opt({.long_name_  = "--format",
                                             .value_      = etcli::value_kind::choice,
                                             .action_     = etcli::option_action::set,
                                             .completion_ = etcli::choice_completion("json", "text")})),
  });
  constexpr tokens_of<2> bad{"--format", "jsno"};
  constexpr auto         chosen = etcli::parse<choosy>(etcli::borrowed_arguments::from_arguments(bad));
  static_assert(chosen.error().suggestion_index() == 0);
  static_assert(chosen.error().suggestion().empty());
  static_assert(error_line_is<choosy>(bad, "error: unrecognized choice value 'jsno'; did you mean 'json'?"));
}

TEST_CASE("errors with a suggestion compare equal by what they suggest", "[lifecycle][suggestion]") {
  constexpr tokens_of<1> near{"--forse"};
  constexpr tokens_of<1> far{"--zzzzzzz"};
  auto const             first  = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(near)).error();
  auto const             second = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(near)).error();
  REQUIRE(first == second);
  REQUIRE_FALSE(first == etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(far)).error());
  // Copying an error with a short suggestion keeps the suggestion readable.
  constexpr tokens_of<1> short_typo{"-q"};
  auto const             original = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(short_typo)).error();
  auto const             copy     = original;
  REQUIRE(copy.suggestion() == "-f");
  REQUIRE(original == copy);
}

TEST_CASE("suggesting does not allocate", "[lifecycle][allocation]") {
  constexpr tokens_of<1> unknown_command{"cpoy"};
  constexpr tokens_of<1> unknown_long{"--forse=1"};
  constexpr tokens_of<1> unknown_short{"-q"};
  std::array<char, 512>  buffer{};
  etcli::text_sink       sink{buffer};

  constexpr tokens_of<2> staged_typo{"group", "inn"};
  constexpr tokens_of<1> staged_near{"cpoy"};
  std::string_view       staged_suggestion;
  etcli_test::allocation_forbidden = true;
  {
    // The staged path, near and far.
    auto const near_error = staged_error<tree>(staged_near);
    staged_suggestion     = near_error.suggestion();
    etcli::render_parse_error(tree, near_error, sink);
    sink.write('\n');
    etcli::render_parse_error(tree, staged_error<tree>(staged_typo), sink);
    sink.write('\n');
  }
  for (auto const* tokens : {&unknown_command, &unknown_long, &unknown_short}) {
    auto const state = etcli::parse<tree>(etcli::borrowed_arguments::from_arguments(*tokens));
    etcli::render_parse_error(tree, state.error(), sink);
    sink.write('\n');
  }
  etcli_test::allocation_forbidden = false;

  REQUIRE(staged_suggestion == "copy");
  REQUIRE(sink.view() == "error: unrecognized command 'cpoy'; did you mean 'copy'?\n"
                         "error: unrecognized command 'inn'\n"
                         "error: unrecognized command 'cpoy'; did you mean 'copy'?\n"
                         "error: unrecognized option '--forse=1'; did you mean '--force'?\n"
                         "error: unrecognized short option '-q'; did you mean '-f'?\n");
}
