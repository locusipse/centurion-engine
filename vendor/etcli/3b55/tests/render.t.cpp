// @file render.t.cpp
// @brief Unit tests for `etcli:render` — help text and parse diagnostics.
//
// The layout assertions here are exact, whole-output string comparisons run
// under `static_assert`. That is deliberate and slightly unusual: it means any
// change to spacing, section order, or wording fails the build and has to be
// re-approved by editing an expectation, rather than drifting silently.
// Help text is a user interface; a test that only checked "contains
// --verbose" would let its layout rot while staying green.
//
// Whole-output comparison is only affordable because rendering is `constexpr`
// and writes into caller storage — there is no allocation and no I/O to mock,
// so the expected page is just a string literal.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace etcli_test {
extern bool allocation_forbidden;
} // namespace etcli_test

namespace {

// One tree exercising every branch the renderer has: a short-named option, a
// long-only option, a declared choice set, a hidden option, a deprecated one,
// a subcommand, required and variadic positionals, and inherited options.
constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Does a thing",
    .description_ = "Longer prose about it.",
    .options_     = etcli::options(etcli::opt({.long_name_   = "--config",
                                               .short_name_  = 'c',
                                               .description_ = "Config file",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set}),
                                   etcli::opt({.long_name_   = "--verbose",
                                               .short_name_  = 'v',
                                               .description_ = "Be loud",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true}),
                                   etcli::opt({.long_name_   = "--format",
                                               .description_ = "Output format",
                                               .value_       = etcli::value_kind::choice,
                                               .action_      = etcli::option_action::set,
                                               .completion_  = etcli::choice_completion("json", "text")}),
                                   etcli::opt({.long_name_   = "--secret",
                                               .description_ = "Hidden",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true,
                                               .visibility_  = etcli::visibility::hidden}),
                                   etcli::opt({.long_name_   = "--old",
                                               .description_ = "Legacy",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true,
                                               .visibility_  = etcli::visibility::deprecated})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_        = "copy",
        .summary_     = "Copy files",
        .options_     = etcli::options(etcli::opt({.long_name_   = "--force",
                                                   .short_name_  = 'f',
                                                   .description_ = "Overwrite",
                                                   .value_       = etcli::value_kind::boolean,
                                                   .action_      = etcli::option_action::set_true})),
        .positionals_ = etcli::positionals(
            etcli::pos({.name_ = "source", .description_ = "Input path", .value_ = etcli::value_kind::text, .required_ = true}),
            etcli::pos({.name_          = "extra",
                        .description_   = "More",
                        .value_         = etcli::value_kind::text,
                        .required_      = false,
                        .maximum_count_ = 3})),
    })),
});

static_assert(etcli::valid(tree));

constexpr std::size_t root_index = 0;
constexpr std::size_t copy_index = 1;

// Render into constant-evaluated storage and compare inside the evaluation:
// the buffer is local, so the comparison has to happen before it dies.
template <std::size_t Capacity = 2048>
consteval auto help_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(tree, command, sink);
  return sink.view() == expected;
}

template <std::size_t Capacity = 256>
consteval auto usage_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_usage(tree, command, sink);
  return sink.view() == expected;
}

template <std::size_t Capacity = 256>
consteval auto diagnostic_is(etcli::parse_error const& error, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_parse_error(tree, error, sink);
  return sink.view() == expected;
}

} // namespace

TEST_CASE("root help renders exactly", "[render][help]") {
  // Hidden options are absent; the deprecated one is present and marked. The
  // label column is shared across sections, so `Commands:` lines up with
  // `Options:` rather than aligning only within itself.
  static_assert(help_is(root_index, "Does a thing\n"
                                    "\n"
                                    "Usage: tool [OPTIONS] <command>\n"
                                    "\n"
                                    "Longer prose about it.\n"
                                    "\n"
                                    "Options:\n"
                                    "  -c, --config <text>       Config file\n"
                                    "  -v, --verbose             Be loud\n"
                                    "      --format <json|text>  Output format\n"
                                    "      --old                 Legacy (deprecated)\n"
                                    "\n"
                                    "Commands:\n"
                                    "  copy                      Copy files\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("subcommand help renders exactly", "[render][help]") {
  // Arguments precede Options: what the caller must supply reads before what
  // they may tune. Inherited options get their own section — the parser really
  // does accept them here, so omitting them would be a lie, but listing them
  // as locally declared would be a different one.
  static_assert(help_is(copy_index, "Copy files\n"
                                    "\n"
                                    "Usage: tool copy [OPTIONS] <source> [extra...]\n"
                                    "\n"
                                    "Arguments:\n"
                                    "  source                    Input path\n"
                                    "  extra                     More\n"
                                    "\n"
                                    "Options:\n"
                                    "  -f, --force               Overwrite\n"
                                    "\n"
                                    "Global options:\n"
                                    "  -c, --config <text>       Config file\n"
                                    "  -v, --verbose             Be loud\n"
                                    "      --format <json|text>  Output format\n"
                                    "      --old                 Legacy (deprecated)\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("usage names the full command path", "[render][usage]") {
  // `tool copy`, not `copy`: a usage line is something a reader retypes.
  static_assert(usage_is(root_index, "Usage: tool [OPTIONS] <command>"));
  static_assert(usage_is(copy_index, "Usage: tool copy [OPTIONS] <source> [extra...]"));
  SUCCEED("compile-time only");
}

TEST_CASE("a command with nothing declared renders a bare usage line", "[render][help]") {
  // Empty sections are omitted rather than rendered as empty headings.
  static constexpr auto bare = etcli::cmd({.name_ = "bare", .summary_ = "Nothing declared"});
  std::array<char, 256> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_help(bare, 0, sink);
  REQUIRE(sink.view() == "Nothing declared\n\nUsage: bare\n");
}

TEST_CASE("rendering into nothing measures the exact requirement", "[render][measure]") {
  // The property that makes exact-size buffers possible without allocating:
  // the sink keeps counting past capacity, so a zero-length render is a
  // measurement produced by the same code path that does the real render.
  constexpr auto measured = [] {
    etcli::text_sink sink{std::span<char>{}};
    return etcli::render_help(tree, root_index, sink);
  }();
  static_assert(measured.size_ == 0);
  static_assert(measured.truncated_);
  static_assert(measured.required_ > 0);

  constexpr auto rendered = [] {
    std::array<char, 2048> buffer{};
    etcli::text_sink       sink{buffer};
    return etcli::render_help(tree, root_index, sink);
  }();
  static_assert(!rendered.truncated_);
  static_assert(rendered.size_ == rendered.required_);

  // The measurement and the real render must agree; two code paths that could
  // disagree is exactly what this design avoids.
  static_assert(measured.required_ == rendered.required_);
  SUCCEED("compile-time only");
}

TEST_CASE("truncation is reported, never silent", "[render][measure]") {
  // ADR 0002: capacity exhaustion is a structured outcome. Help text that
  // quietly loses its last three options is worse than none, because it looks
  // correct.
  constexpr auto full = [] {
    etcli::text_sink sink{std::span<char>{}};
    return etcli::render_help(tree, root_index, sink).required_;
  }();

  std::array<char, 32> small{};
  etcli::text_sink     sink{small};
  auto const           result = etcli::render_help(tree, root_index, sink);

  REQUIRE(result.truncated_);
  REQUIRE(result.size_ == small.size());
  REQUIRE(result.required_ == full);
  // What did fit is a correct prefix, not corrupted or partially overwritten.
  REQUIRE(result.size_ <= result.required_);
  REQUIRE(sink.view() == std::string_view{"Does a thing\n\nUsage: tool [OPTION"}.substr(0, small.size()));
}

TEST_CASE("an out-of-range command index renders nothing", "[render][help]") {
  std::array<char, 128> buffer{};
  etcli::text_sink      sink{buffer};
  auto const            result = etcli::render_help(tree, 99, sink);
  REQUIRE(result.size_ == 0);
  REQUIRE(result.required_ == 0);
  REQUIRE_FALSE(result.truncated_);
}

TEST_CASE("parse diagnostics name the offending token", "[render][diagnostic]") {
  static_assert(diagnostic_is({.category_ = etcli::parse_error_category::unknown_long_option, .token_ = "--nope"},
                              "error: unrecognized option '--nope'"));
  static_assert(diagnostic_is({.category_ = etcli::parse_error_category::unknown_command, .token_ = "nope"},
                              "error: unrecognized command 'nope'"));
  static_assert(diagnostic_is({.category_ = etcli::parse_error_category::missing_option_value, .token_ = "--config"},
                              "error: option requires a value '--config'"));
  static_assert(diagnostic_is({.category_ = etcli::parse_error_category::too_many_positionals, .token_ = "spare"},
                              "error: unexpected extra argument 'spare'"));
  SUCCEED("compile-time only");
}

TEST_CASE("a short-option diagnostic quotes the character, not the cluster", "[render][diagnostic]") {
  // The token here is the whole cluster (`-vx`); quoting it would point at
  // three characters when exactly one is wrong.
  static_assert(
      diagnostic_is({.category_ = etcli::parse_error_category::unknown_short_option, .token_ = "-vx", .short_name_ = 'x'},
                    "error: unrecognized short option '-x'"));
  SUCCEED("compile-time only");
}

TEST_CASE("a missing positional is named rather than quoted", "[render][diagnostic]") {
  // There is no offending token to quote — the argument is absent. Quoting the
  // empty string would be worse than saying which one is missing.
  static_assert(diagnostic_is({.category_         = etcli::parse_error_category::missing_required_positional,
                               .command_index_    = copy_index,
                               .positional_index_ = 0},
                              "error: missing required argument <source>"));
  SUCCEED("compile-time only");
}

TEST_CASE("a successful parse renders no diagnostic", "[render][diagnostic]") {
  // So a caller can render unconditionally after every parse and print only
  // what comes back.
  static_assert(diagnostic_is({}, ""));
  SUCCEED("compile-time only");
}

TEST_CASE("every parse-error category has diagnostic text", "[render][diagnostic]") {
  // A new category must not render as a silently empty line.
  using category = etcli::parse_error_category;
  for (auto const value :
       {category::unknown_command, category::unknown_long_option, category::unknown_short_option, category::missing_option_value,
        category::unexpected_option_value, category::unknown_choice, category::rejected_value,
        category::missing_required_positional, category::too_many_positionals, category::capacity_exceeded}) {
    INFO("category " << static_cast<int>(value));
    REQUIRE_FALSE(etcli::parse_error_text(value).empty());
  }
  REQUIRE(etcli::parse_error_text(category::none).empty());
}

TEST_CASE("rendering allocates nothing", "[render][allocation]") {
  // ADR 0002 names help and diagnostic rendering explicitly, because this is
  // the stage where a std::string return would be the natural thing to reach
  // for. Armed across a full help render and a diagnostic render, into caller
  // storage, with the results captured before disarming so Catch2's own
  // allocating assertion machinery never runs inside the guarded region.
  std::array<char, 2048> help_buffer{};
  std::array<char, 256>  error_buffer{};
  etcli::render_result   help_result{};
  etcli::render_result   error_result{};
  std::size_t            help_size = 0;

  {
    etcli_test::allocation_forbidden = true;
    etcli::text_sink help_sink{help_buffer};
    help_result = etcli::render_help(tree, copy_index, help_sink);
    help_size   = help_sink.view().size();

    etcli::text_sink error_sink{error_buffer};
    error_result = etcli::render_parse_error(
        tree, {.category_ = etcli::parse_error_category::unknown_long_option, .token_ = "--nope"}, error_sink);
    etcli_test::allocation_forbidden = false;
  }

  REQUIRE_FALSE(help_result.truncated_);
  REQUIRE(help_size > 0);
  REQUIRE_FALSE(error_result.truncated_);
  REQUIRE(error_result.size_ > 0);
}

namespace {

// Rendering must not care how a tree was built. A derived tree is the same
// value as a written one (derive.t.cpp asserts that), so this is really a
// check that nothing in :render reached for declaration-time context that
// derivation does not produce — descriptions, for instance, which a spec type
// cannot supply and which must therefore render as empty rather than as
// garbage.
struct derived_spec {
  bool             verbose_{};
  std::string_view output_{};
};

} // namespace

namespace etcli {

/// @brief Description for the render-a-derived-tree test.
template <>
struct describe<derived_spec> {
  /// @brief One flag and one text option.
  static constexpr std::array<field_info, 2> fields{{
      {.name_ = "verbose_", .index_ = 0, .value_ = value_kind_of<bool>()},
      {.name_ = "output_", .index_ = 1, .value_ = value_kind_of<std::string_view>()},
  }};
};

} // namespace etcli

TEST_CASE("a derived tree renders help like any other", "[render][derive]") {
  static constexpr auto derived = etcli::cmd_from<derived_spec>("tool", "Derived");

  std::array<char, 512> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_help(derived, 0, sink);

  // Descriptions are empty because a struct cannot supply them, so the label
  // column is padded and the lines simply end there. That is the honest
  // rendering of what was declared, not a defect.
  REQUIRE(sink.view() == "Derived\n"
                         "\n"
                         "Usage: tool [OPTIONS]\n"
                         "\n"
                         "Options:\n"
                         "      --verbose\n"
                         "      --output <text>\n");
}

namespace {

// Aliases and constraints are both declared, both enforced by the parser, and
// both were invisible in help until this fixture existed. A caller could type
// `cp` or `--out` and have it work while help never mentioned either; a
// mutual-exclusion group could reject an invocation for a reason help never
// stated.
constexpr auto annotated = etcli::cmd({
    .name_        = "tool",
    .summary_     = "Aliases and constraints",
    .options_     = etcli::options(etcli::opt({.long_name_   = "--output",
                                               .short_name_  = 'o',
                                               .description_ = "Where to write",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set,
                                               .aliases_     = etcli::option_aliases("--out")}),
                                   etcli::opt({.long_name_   = "--json",
                                               .description_ = "JSON output",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true}),
                                   etcli::opt({.long_name_   = "--text",
                                               .description_ = "Text output",
                                               .value_       = etcli::value_kind::boolean,
                                               .action_      = etcli::option_action::set_true})),
    .constraints_ = etcli::constraints(etcli::constraint(
        {.kind_ = etcli::constraint_kind::mutual_exclusion, .name_ = "format", .members_ = etcli::members("--json", "--text")})),
    .subcommands_ = etcli::subcommands(etcli::cmd({
        .name_    = "copy",
        .summary_ = "Copy files",
        .aliases_ = etcli::command_aliases("cp"),
    })),
});

static_assert(etcli::valid(annotated));

} // namespace

namespace {

// A required option is annotated in help for the same reason aliases and
// constraints are: the parser rejects an invocation that omits it, so help that
// looked identical for a required and an optional option would be documentation
// disagreeing with behavior. The annotation shares the column `(deprecated)`
// uses, and a description-less required option still gets one — which is the
// case a derived tree produces, since derivation supplies no descriptions.
constexpr auto required_page = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Required options",
    .options_ = etcli::options(
        etcli::opt({.long_name_   = "--config",
                    .short_name_  = 'c',
                    .description_ = "Config file",
                    .value_       = etcli::value_kind::text,
                    .action_      = etcli::option_action::set,
                    .required_    = true}),
        etcli::opt(
            {.long_name_ = "--bare", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set, .required_ = true}),
        etcli::opt({.long_name_   = "--verbose",
                    .description_ = "Chatter",
                    .value_       = etcli::value_kind::boolean,
                    .action_      = etcli::option_action::set_true})),
});

static_assert(etcli::valid(required_page));

} // namespace

TEST_CASE("help annotates required options", "[render][help][required]") {
  std::array<char, 512> buffer{};
  etcli::text_sink      sink{buffer};
  REQUIRE_FALSE(etcli::render_help(required_page, 0, sink).truncated_);

  REQUIRE(sink.view() == "Required options\n"
                         "\n"
                         "Usage: tool [OPTIONS]\n"
                         "\n"
                         "Options:\n"
                         "  -c, --config <text>  Config file (required)\n"
                         "      --bare <text>    (required)\n"
                         "      --verbose        Chatter\n");
}

TEST_CASE("help shows alternate spellings and declared constraints", "[render][help]") {
  std::array<char, 1024> buffer{};
  etcli::text_sink       sink{buffer};
  REQUIRE_FALSE(etcli::render_help(annotated, 0, sink).truncated_);

  REQUIRE(sink.view() == "Aliases and constraints\n"
                         "\n"
                         "Usage: tool [OPTIONS] <command>\n"
                         "\n"
                         "Options:\n"
                         "  -o, --output, --out <text>  Where to write\n"
                         "      --json                  JSON output\n"
                         "      --text                  Text output\n"
                         "\n"
                         "Constraints:\n"
                         "  format: at most one of --json, --text\n"
                         "\n"
                         "Commands:\n"
                         "  copy, cp                    Copy files\n");
}

TEST_CASE("an unnamed constraint group renders without a label", "[render][help]") {
  static constexpr auto unnamed = etcli::cmd(
      {.name_    = "tool",
       .summary_ = "Unnamed group",
       .options_ = etcli::options(
           etcli::opt({.long_name_ = "--a", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true}),
           etcli::opt({.long_name_ = "--b", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
       .constraints_ = etcli::constraints(
           etcli::constraint({.kind_ = etcli::constraint_kind::exactly_one, .members_ = etcli::members("--a", "--b")}))});
  static_assert(etcli::valid(unnamed));

  std::array<char, 512> buffer{};
  etcli::text_sink      sink{buffer};
  etcli::render_help(unnamed, 0, sink);

  REQUIRE(sink.view().find("\nConstraints:\n  exactly one of --a, --b\n") != std::string_view::npos);
}

TEST_CASE("aliases widen the shared label column", "[render][help]") {
  // The alias-aware label is what the column width is measured from, so the
  // Commands section still lines up with Options rather than being computed
  // from a name that is no longer what gets printed.
  std::array<char, 1024> buffer{};
  etcli::text_sink       sink{buffer};
  etcli::render_help(annotated, 0, sink);

  auto const text    = sink.view();
  auto const json_at = text.find("JSON output");
  auto const copy_at = text.find("Copy files");
  auto const line_of = [text](std::size_t position) { return position - text.rfind('\n', position) - 1; };
  REQUIRE(json_at != std::string_view::npos);
  REQUIRE(copy_at != std::string_view::npos);
  REQUIRE(line_of(json_at) == line_of(copy_at));
}

namespace {

// The page with its `ESC [ ... m` sequences taken out: what a terminal that
// ignored colour would show.
template <std::size_t Capacity>
consteval auto without_escapes(std::string_view page) -> std::array<char, Capacity> {
  std::array<char, Capacity> kept{};
  std::size_t                size = 0;
  for (std::size_t index = 0; index < page.size(); ++index) {
    if (page[index] == '\x1b') {
      while (index < page.size() && page[index] != 'm') {
        ++index;
      }
      continue;
    }
    kept.at(size++) = page[index];
  }
  return kept;
}

// Whether the coloured page, stripped of its escapes, is byte for byte the plain
// page, for one command of one tree (SPEC-RENDER-10).
template <auto Tree, std::size_t Command>
consteval auto colour_strips_to_plain() -> bool {
  std::array<char, 4096> plain_buffer{};
  etcli::text_sink       plain{plain_buffer};
  etcli::render_help(Tree, Command, plain);
  std::array<char, 4096> coloured_buffer{};
  etcli::text_sink       coloured{coloured_buffer};
  etcli::render_help(Tree, Command, coloured, etcli::render_options{.color_ = true});
  if (coloured.truncated() || coloured.view().size() <= plain.view().size()) {
    return false;
  }
  auto const stripped = without_escapes<4096>(coloured.view());
  return std::string_view{stripped.data(), plain.view().size()} == plain.view() && stripped.at(plain.view().size()) == '\0';
}

template <std::size_t Capacity = 2048>
consteval auto coloured_help_is(std::size_t command, std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(tree, command, sink, etcli::render_options{.color_ = true});
  return sink.view() == expected;
}

} // namespace

TEST_CASE("coloured root help wraps headers in bold and names in cyan", "[render][help][color]") {
  // Bold is ESC[1m, cyan ESC[36m, both closed by ESC[0m. The usage line, the
  // summary and the descriptions stay plain; the value placeholder is outside the
  // cyan run, and the padding is the plain page's, so the columns still line up.
  static_assert(coloured_help_is(root_index, "Does a thing\n"
                                             "\n"
                                             "Usage: tool [OPTIONS] <command>\n"
                                             "\n"
                                             "Longer prose about it.\n"
                                             "\n"
                                             "\x1b[1mOptions:\x1b[0m\n"
                                             "  \x1b[36m-c, --config\x1b[0m <text>       Config file\n"
                                             "  \x1b[36m-v, --verbose\x1b[0m             Be loud\n"
                                             "      \x1b[36m--format\x1b[0m <json|text>  Output format\n"
                                             "      \x1b[36m--old\x1b[0m                 Legacy (deprecated)\n"
                                             "\n"
                                             "\x1b[1mCommands:\x1b[0m\n"
                                             "  \x1b[36mcopy\x1b[0m                      Copy files\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("coloured subcommand help colours arguments, local and global sections", "[render][help][color]") {
  // Positional names are not command or option names, so `Arguments:` has a bold
  // header and plain entries.
  static_assert(coloured_help_is(copy_index, "Copy files\n"
                                             "\n"
                                             "Usage: tool copy [OPTIONS] <source> [extra...]\n"
                                             "\n"
                                             "\x1b[1mArguments:\x1b[0m\n"
                                             "  source                    Input path\n"
                                             "  extra                     More\n"
                                             "\n"
                                             "\x1b[1mOptions:\x1b[0m\n"
                                             "  \x1b[36m-f, --force\x1b[0m               Overwrite\n"
                                             "\n"
                                             "\x1b[1mGlobal options:\x1b[0m\n"
                                             "  \x1b[36m-c, --config\x1b[0m <text>       Config file\n"
                                             "  \x1b[36m-v, --verbose\x1b[0m             Be loud\n"
                                             "      \x1b[36m--format\x1b[0m <json|text>  Output format\n"
                                             "      \x1b[36m--old\x1b[0m                 Legacy (deprecated)\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("a coloured page without its escapes is the plain page", "[render][help][color]") {
  static_assert(colour_strips_to_plain<tree, root_index>());
  static_assert(colour_strips_to_plain<tree, copy_index>());
  // Aliases, a negation, constraints and a command with aliases, all on one page.
  static_assert(colour_strips_to_plain<annotated, 0>());
  SUCCEED("compile-time only");
}

TEST_CASE("plain help is unchanged by the colour option's default", "[render][help][color]") {
  std::array<char, 2048> implicit_buffer{};
  etcli::text_sink       implicit_sink{implicit_buffer};
  etcli::render_help(tree, root_index, implicit_sink);
  std::array<char, 2048> explicit_buffer{};
  etcli::text_sink       explicit_sink{explicit_buffer};
  etcli::render_help(tree, root_index, explicit_sink, etcli::render_options{});
  REQUIRE(implicit_sink.view() == explicit_sink.view());
  REQUIRE(implicit_sink.view().find('\x1b') == std::string_view::npos);
}

TEST_CASE("coloured help reports truncation like plain help", "[render][help][color][measure]") {
  etcli::text_sink       measure{std::span<char>{}};
  auto const             needed = etcli::render_help(tree, root_index, measure, etcli::render_options{.color_ = true}).required_;
  std::array<char, 2048> exact{};
  etcli::text_sink       fits{std::span{exact}.first(needed)};
  REQUIRE_FALSE(etcli::render_help(tree, root_index, fits, etcli::render_options{.color_ = true}).truncated_);
  etcli::text_sink short_of{std::span{exact}.first(needed - 1)};
  REQUIRE(etcli::render_help(tree, root_index, short_of, etcli::render_options{.color_ = true}).truncated_);
}

// --- value names, durations and paths (parity step 4b, P-170) -------------------

namespace {

constexpr auto at_most_100(std::string_view text) noexcept -> std::optional<std::string_view> {
  auto const number = etcli::convert_unsigned_integer(text);
  if (!number || *number > 100) {
    return "must be at most 100";
  }
  return std::nullopt;
}

// A value name replaces the kind's placeholder; a duration and a path show their
// own; a choice shows its candidates and takes no name. A validator changes
// nothing on the page.
constexpr auto named = etcli::cmd({
    .name_    = "tool",
    .summary_ = "Names its values",
    .options_ =
        etcli::options(etcli::opt({.long_name_   = "--output",
                                   .short_name_  = 'o',
                                   .description_ = "Where to write",
                                   .value_       = etcli::value_kind::text,
                                   .action_      = etcli::option_action::set,
                                   .value_name_  = "FILE"}),
                       etcli::opt({.long_name_     = "--timeout",
                                   .description_   = "Give up after",
                                   .value_         = etcli::value_kind::duration,
                                   .default_value_ = "10m"}),
                       etcli::opt({.long_name_ = "--config", .description_ = "Settings", .value_ = etcli::value_kind::path}),
                       etcli::opt({.long_name_   = "--target",
                                   .description_ = "Target directory",
                                   .value_       = etcli::value_kind::path,
                                   .action_      = etcli::option_action::append,
                                   .value_name_  = "DIR",
                                   .completion_  = etcli::directory_completion()}),
                       etcli::opt({.long_name_   = "--percent",
                                   .description_ = "A share",
                                   .value_       = etcli::value_kind::unsigned_integer,
                                   .validator_   = at_most_100}),
                       etcli::opt({.long_name_  = "--verbose",
                                   .value_      = etcli::value_kind::boolean,
                                   .action_     = etcli::option_action::set,
                                   .value_name_ = "WHEN"}),
                       etcli::opt({.long_name_  = "--format",
                                   .value_      = etcli::value_kind::choice,
                                   .completion_ = etcli::choice_completion("json", "text")})),
    .positionals_ =
        etcli::positionals(etcli::pos({.name_ = "input", .description_ = "Input path", .value_ = etcli::value_kind::path})),
});

static_assert(etcli::valid(named));

template <std::size_t Capacity = 1024>
consteval auto named_help_is(std::string_view expected) -> bool {
  std::array<char, Capacity> buffer{};
  etcli::text_sink           sink{buffer};
  etcli::render_help(named, 0, sink);
  return sink.view() == expected;
}

} // namespace

TEST_CASE("help shows a value name in place of the kind's placeholder", "[render][help][value-name]") {
  static_assert(named_help_is("Names its values\n"
                              "\n"
                              "Usage: tool [OPTIONS] <input>\n"
                              "\n"
                              "Arguments:\n"
                              "  input                     Input path\n"
                              "\n"
                              "Options:\n"
                              "  -o, --output <FILE>       Where to write\n"
                              "      --timeout <duration>  Give up after (default: 10m)\n"
                              "      --config <path>       Settings\n"
                              "      --target <DIR>        Target directory\n"
                              "      --percent <uint>      A share\n"
                              "      --verbose <WHEN>\n"
                              "      --format <json|text>\n"));
  SUCCEED("compile-time only");
}

TEST_CASE("a rejected value is rendered with the validator's message", "[render][diagnostic][validators]") {
  static_assert(diagnostic_is(
      {.category_ = etcli::parse_error_category::rejected_value, .token_ = "99999", .message_ = "must be at most 65535"},
      "error: invalid value '99999': must be at most 65535"));
  // The token is quoted even when empty, and a message that is empty is left out.
  static_assert(
      diagnostic_is({.category_ = etcli::parse_error_category::rejected_value, .token_ = "", .message_ = "must not be empty"},
                    "error: invalid value '': must not be empty"));
  static_assert(
      diagnostic_is({.category_ = etcli::parse_error_category::rejected_value, .token_ = "x"}, "error: invalid value 'x'"));
  SUCCEED("compile-time only");
}
