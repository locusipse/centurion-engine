// @file generate_golden.t.cpp
// @brief Parity of the generators with etcli-zig's output (SPEC-GEN-4).
//
// Two trees, each written in Zig and in C++:
//
// - `tests/golden/etcli-zig/` holds etcli-zig's snapshot files
//   (`integration_tests/snapshots/`) at commit 7944eca, unchanged, and `tree`
//   below is that snapshot tree in C++.
// - `tests/golden/tree-b/` holds what that same etcli-zig commit writes for a
//   second tree (`tree_b.zig` there, built against an unmodified checkout), which
//   covers what the snapshot tree does not: hidden and deprecated commands and
//   options, nested commands, inherited options, environment variables, escaping
//   and every documentation field. `tree_b` below is that tree in C++.
//
// Where the two languages cannot say the same thing the expected output is the
// golden with the substitutions listed in `exceptions` and in docs/parity.md;
// nothing else may differ.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;
import etcli.generate;

namespace {

// "Increase debug verbosity (repeatable)" is longer than the default text bound.
constexpr etcli::capacities caps{.max_text_ = 48};
using cli = etcli::declaration_profile<caps>;

constexpr auto tree = cli::cmd({
    .name_        = "tool",
    .summary_     = "Snapshot tool",
    .options_     = cli::options(cli::opt({.long_name_   = "--verbose",
                                           .short_name_  = 'v',
                                           .description_ = "Verbose output",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::set_true}),
                                 cli::opt({.long_name_   = "--debug",
                                           .short_name_  = 'd',
                                           .description_ = "Increase debug verbosity (repeatable)",
                                           .value_       = etcli::value_kind::boolean,
                                           .action_      = etcli::option_action::count}),
                                 cli::opt({.long_name_     = "--color",
                                           .description_   = "When to colorize output",
                                           .value_         = etcli::value_kind::choice,
                                           .action_        = etcli::option_action::set,
                                           .default_value_ = "auto",
                                           .completion_    = etcli::choice_completion<caps>("auto", "always", "never")})),
    .constraints_ = cli::constraints(cli::constraint(
        {.kind_ = etcli::constraint_kind::at_least_one, .name_ = "display", .members_ = cli::members("--verbose", "--color")})),
    .subcommands_ = cli::subcommands(cli::cmd({
        .name_        = "run",
        .summary_     = "Run target",
        .aliases_     = cli::command_aliases("r"),
        .options_     = cli::options(cli::opt({.long_name_   = "--name",
                                               .description_ = "Target name",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set,
                                               .value_name_  = "NAME",
                                               .aliases_     = cli::option_aliases("--target-name")}),
                                     cli::opt({.long_name_     = "--format",
                                               .short_name_    = 'f',
                                               .description_   = "Output format",
                                               .value_         = etcli::value_kind::choice,
                                               .action_        = etcli::option_action::set,
                                               .default_value_ = "text",
                                               .completion_    = etcli::choice_completion<caps>("json", "text", "yaml")}),
                                     cli::opt({.long_name_     = "--rate",
                                               .description_   = "Sampling rate",
                                               .value_         = etcli::value_kind::floating,
                                               .action_        = etcli::option_action::set,
                                               .default_value_ = "1.5"}),
                                     cli::opt({.long_name_     = "--interval",
                                               .description_   = "Poll interval",
                                               .value_         = etcli::value_kind::duration,
                                               .action_        = etcli::option_action::set,
                                               .default_value_ = "10m"}),
                                     cli::opt({.long_name_   = "--config",
                                               .description_ = "Config file path",
                                               .value_       = etcli::value_kind::path,
                                               .action_      = etcli::option_action::set}),
                                     cli::opt({.long_name_   = "--tag",
                                               .description_ = "Repeatable tag",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::append}),
                                     cli::opt({.long_name_   = "--host",
                                               .description_ = "Target host (dynamic)",
                                               .value_       = etcli::value_kind::text,
                                               .action_      = etcli::option_action::set,
                                               .completion_  = etcli::dynamic_completion<caps>("hosts")})),
        .positionals_ = cli::positionals(
            cli::pos({.name_ = "target", .description_ = "Target id", .value_ = etcli::value_kind::text, .required_ = true}),
            cli::pos({.name_          = "label",
                      .description_   = "Optional label",
                      .value_         = etcli::value_kind::text,
                      .required_      = false,
                      .default_value_ = "none"})),
        .constraints_ = cli::constraints(cli::constraint(
            {.kind_ = etcli::constraint_kind::at_least_one, .name_ = "run-input", .members_ = cli::members("--name", "--host")})),
    })),
});

static_assert(etcli::valid(tree));

inline constexpr auto docs = etcli::docs<tree>(etcli::document<"run">({
    .examples_ = etcli::examples(
        etcli::example({.title_ = "Run", .command_ = "tool run --name demo alpha", .description_ = "Runs alpha."})),
    .exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 0, .description_ = "Success."})),
    .see_also_   = etcli::lines("tool(1)"),
    .homepage_   = "https://example.test/tool",
    .license_    = "MIT",
}));

// Tree B, the C++ form of tests/golden/tree-b/tree_b.zig.
constexpr etcli::capacities caps_b{.max_text_ = 64, .max_options_ = 8, .max_nodes_ = 8};
using cli_b = etcli::declaration_profile<caps_b>;

constexpr auto tree_b = cli_b::cmd({
    .name_    = "tool",
    .summary_ = "Tree B: hidden, deprecated, inherited and escaped",
    .options_ =
        cli_b::options(cli_b::opt({.long_name_   = "--global",
                                   .short_name_  = 'g',
                                   .description_ = "Global flag",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true}),
                       cli_b::opt({.long_name_   = "--quiet",
                                   .description_ = "Hidden flag",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true,
                                   .visibility_  = etcli::visibility::hidden}),
                       cli_b::opt({.long_name_   = "--old",
                                   .description_ = "Legacy flag",
                                   .value_       = etcli::value_kind::boolean,
                                   .action_      = etcli::option_action::set_true,
                                   .visibility_  = etcli::visibility::deprecated,
                                   .deprecation_ = etcli::deprecation<caps_b>{.replacement_ = "--new", .message_ = "Replaced."}}),
                       cli_b::opt({.long_name_   = "--level",
                                   .short_name_  = 'l',
                                   .description_ = "Verbosity level",
                                   .value_       = etcli::value_kind::signed_integer,
                                   .action_      = etcli::option_action::set,
                                   .environment_ = "TOOL_LEVEL"}),
                       cli_b::opt({.long_name_   = "--out",
                                   .description_ = "Write to C:\\tmp \"quoted\"\tand tabbed",
                                   .value_       = etcli::value_kind::text,
                                   .action_      = etcli::option_action::set,
                                   .value_name_  = "FILE"}),
                       cli_b::opt({.long_name_     = "--workdir",
                                   .description_   = "Working directory",
                                   .value_         = etcli::value_kind::path,
                                   .action_        = etcli::option_action::set,
                                   .default_value_ = ".",
                                   .completion_    = etcli::directory_completion<caps_b>()})),
    .constraints_ = cli_b::constraints(cli_b::constraint({.kind_    = etcli::constraint_kind::mutual_exclusion,
                                                          .name_    = "level-or-out",
                                                          .members_ = cli_b::members("--level", "--out")})),
    .subcommands_ = cli_b::subcommands(
        cli_b::cmd({
            .name_        = "group",
            .summary_     = "Parent command",
            .description_ = "Longer prose about the parent.",
            .aliases_     = cli_b::command_aliases("g", "grp"),
            .options_     = cli_b::options(cli_b::opt({.long_name_   = "--profile",
                                                       .description_ = "Profile name",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::set}),
                                           cli_b::opt({.long_name_   = "--secret",
                                                       .description_ = "Hidden here",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::set,
                                                       .visibility_  = etcli::visibility::hidden})),
            .subcommands_ = cli_b::subcommands(cli_b::cmd({
                .name_    = "run",
                .summary_ = "Leaf command",
                .options_ = cli_b::options(cli_b::opt({.long_name_     = "--count",
                                                       .short_name_    = 'c',
                                                       .description_   = "Run count",
                                                       .value_         = etcli::value_kind::signed_integer,
                                                       .action_        = etcli::option_action::set,
                                                       .default_value_ = "-3"}),
                                           cli_b::opt({.long_name_     = "--wait",
                                                       .description_   = "Wait",
                                                       .value_         = etcli::value_kind::duration,
                                                       .action_        = etcli::option_action::set,
                                                       .default_value_ = "90s"}),
                                           cli_b::opt({.long_name_   = "--mode",
                                                       .description_ = "Mode",
                                                       .value_       = etcli::value_kind::text,
                                                       .action_      = etcli::option_action::set,
                                                       .completion_  = etcli::static_completion<caps_b>("fast", "slow")})),
                .positionals_ =
                    cli_b::positionals(cli_b::pos({.name_        = "target",
                                                   .description_ = "Target id",
                                                   .value_       = etcli::value_kind::text,
                                                   .required_    = true,
                                                   .completion_  = etcli::static_completion<caps_b>("alpha", "beta")})),
                .constraints_ = cli_b::constraints(cli_b::constraint({.kind_    = etcli::constraint_kind::exactly_one,
                                                                      .name_    = "leaf-scope",
                                                                      .members_ = cli_b::members("--wait", "--count")})),
            })),
        }),
        cli_b::cmd({.name_       = "secret",
                    .summary_    = "Hidden command",
                    .visibility_ = etcli::visibility::hidden,
                    .options_    = cli_b::options(cli_b::opt({.long_name_   = "--x",
                                                              .description_ = "x",
                                                              .value_       = etcli::value_kind::boolean,
                                                              .action_      = etcli::option_action::set_true}))}),
        cli_b::cmd({.name_        = "legacy",
                    .summary_     = "Old command",
                    .visibility_  = etcli::visibility::deprecated,
                    .deprecation_ = etcli::deprecation<caps_b>{.replacement_ = "group", .message_ = "Gone soon."}})),
});

static_assert(etcli::valid(tree_b));

inline constexpr auto docs_b = etcli::docs<tree_b>(
    etcli::document<"">({
        .see_also_   = etcli::lines(),
        .notes_      = etcli::lines(".Starts with a dot", "'Starts with a tick and a \\ backslash"),
        .files_      = etcli::lines("/etc/tool.conf", "~/.toolrc"),
        .bugs_       = etcli::lines("Report at the tracker."),
        .authors_    = etcli::lines("A. Author", "B. Author"),
        .homepage_   = "https://example.test/b",
        .license_    = "MIT",
        .copyright_  = "Copyright 2026",
        .version_    = "1.2.3",
        .source_url_ = "https://example.test/b/src",
    }),
    etcli::document<"group run">({
        .examples_ = etcli::examples(
            etcli::example({.title_ = "Basic", .command_ = "tool group run alpha", .description_ = "Runs alpha."}),
            etcli::example({.command_ = "tool group run beta"})),
        .exit_codes_ = etcli::exit_statuses(etcli::exit_status({.code_ = 0, .description_ = "Success."}),
                                            etcli::exit_status({.code_ = 2, .description_ = "Usage error."})),
    }));

// A substitution applied to a golden before comparing: what etcli-cpp writes in
// place of what etcli-zig writes, because the declaration cannot say the same.
struct substitution {
  std::string_view from_;
  std::string_view to_;
};

auto read_golden(std::string_view relative) -> std::string {
  std::ifstream file{std::string{ETCLI_GOLDEN_DIR} + "/" + std::string{relative}, std::ios::binary};
  REQUIRE(file.good());
  return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

auto replace_all(std::string text, std::string_view from, std::string_view to) -> std::string {
  std::size_t position = 0;
  std::size_t count    = 0;
  while ((position = text.find(from, position)) != std::string::npos) {
    text.replace(position, from.size(), to);
    position += to.size();
    ++count;
  }
  // A substitution that matches nothing is a stale exception: fail it.
  REQUIRE(count > 0);
  return text;
}

auto expected_for(std::string_view relative, std::span<substitution const> exceptions) -> std::string {
  auto text = read_golden(relative);
  for (auto const& each : exceptions) {
    text = replace_all(std::move(text), each.from_, each.to_);
  }
  return text;
}

// Write what a generator produced next to the golden's name, for review, when
// ETCLI_GOLDEN_DUMP names a directory: it is how a deliberate change is diffed.
void dump(std::string_view name, std::string_view actual) {
  if (auto const* directory = std::getenv("ETCLI_GOLDEN_DUMP")) {
    std::ofstream out{std::string{directory} + "/" + std::string{name}, std::ios::binary};
    out << actual;
  }
}

// Render with a generator into a buffer big enough for every golden here. The
// generators are the allocation-free part; the reading above is not.
template <typename Generator>
auto render(Generator const& generator) -> std::string {
  static std::array<char, 1U << 17U> storage;
  etcli::text_sink                   sink{storage};
  auto const                         result = generator(sink);
  REQUIRE_FALSE(result.truncated_);
  return std::string{sink.view()};
}

void check(std::string_view name, std::string_view relative, std::span<substitution const> exceptions, std::string_view actual) {
  dump(name, actual);
  auto const expected = expected_for(relative, exceptions);
  CHECK(std::string{actual} == expected);
}

// --- the exceptions of docs/parity.md, as substitutions -----------------------

// A boolean `set_true` option cannot declare a default, so the snapshot's
// `default: false` and `"default":false` are absent.
// SPEC-SCHEMA-9: the schema's `completion` reports what the tree declares, so a
// choice option lists its candidates and a path option says `files`.
constexpr auto schema_exceptions = std::array{
    substitution{"\"valueName\":\"\",\"default\":false,", "\"valueName\":\"\",\"default\":null,"},
    substitution{"\"description\":\"When to colorize output\",\"completion\":{\"kind\":\"none\",\"values\":[]}",
                 "\"description\":\"When to colorize "
                 "output\",\"completion\":{\"kind\":\"values\",\"values\":[\"auto\",\"always\",\"never\"]}"},
    substitution{
        "\"description\":\"Output format\",\"completion\":{\"kind\":\"none\",\"values\":[]}",
        "\"description\":\"Output format\",\"completion\":{\"kind\":\"values\",\"values\":[\"json\",\"text\",\"yaml\"]}"},
    substitution{"\"description\":\"Config file path\",\"completion\":{\"kind\":\"none\",\"values\":[]}",
                 "\"description\":\"Config file path\",\"completion\":{\"kind\":\"files\",\"values\":[]}"},
    // A constraint group has no description of its own in etcli-cpp.
    substitution{"\"description\":\"Choose at least one display control.\"", "\"description\":\"\""},
    substitution{"\"description\":\"Choose at least one target input.\"", "\"description\":\"\""},
};
// The same for the man page: the group has no description line.
constexpr auto man_exceptions = std::array{
    substitution{"type: bool, default: false", "type: bool"},
    substitution{"\nChoose at least one display control.", ""},
};

inline constexpr etcli::completion_options with_hidden{.include_hidden_ = true};
inline constexpr etcli::completion_options without_deprecated{.include_deprecated_ = false};
inline constexpr etcli::man_options        man_hidden{.include_hidden_ = true};
inline constexpr etcli::man_options        man_titled{.section_                   = 8,
                                                      .title_                     = "My \"Tool\"",
                                                      .date_                      = "2026-12-15",
                                                      .source_                    = "tool 1.2.3",
                                                      .manual_                    = "Admin Manual",
                                                      .include_inherited_options_ = false};
inline constexpr etcli::schema_options     schema_hidden{.include_hidden_ = true};
inline constexpr etcli::schema_options     schema_tree{.include_command_tree_ = true};
inline constexpr etcli::schema_options     schema_lean{
    .include_inherited_options_ = false, .include_docs_ = false, .include_environment_ = false, .include_deprecated_ = false};

// ENVIRONMENT names etcli-cpp's own entry points: `run` and `with_environment`.
constexpr auto environment_wording = std::array{
    substitution{"when invoked through cli.run.", "when invoked through run or with_environment."},
    substitution{"The low-level parse/dispatch APIs do not read the environment.",
                 "The parse and dispatch functions do not read the environment."},
};

} // namespace

TEST_CASE("the snapshot tree's completion scripts equal etcli-zig's", "[generate][golden]") {
  constexpr auto bash = etcli::completion_script<etcli::shell::bash, tree>();
  constexpr auto zsh  = etcli::completion_script<etcli::shell::zsh, tree>();
  constexpr auto fish = etcli::completion_script<etcli::shell::fish, tree>();
  check("tool.bash", "etcli-zig/completion/tool.bash", {}, bash.view());
  check("_tool", "etcli-zig/completion/_tool", {}, zsh.view());
  check("tool.fish", "etcli-zig/completion/tool.fish", {}, fish.view());
}

TEST_CASE("the snapshot tree's man page equals etcli-zig's but for the listed exceptions", "[generate][golden]") {
  auto const page = render([](etcli::text_sink& sink) { return etcli::man_page(tree, 0, docs, sink); });
  check("tool.1", "etcli-zig/man/tool.1", man_exceptions, page);
}

TEST_CASE("the snapshot tree's schema equals etcli-zig's but for the listed exceptions", "[generate][golden]") {
  auto const text = render([](etcli::text_sink& sink) { return etcli::schema_json(tree, docs, sink); });
  check("tool.schema.json", "etcli-zig/schema/tool.schema.json", schema_exceptions, text);
}

TEST_CASE("tree B's completion scripts equal etcli-zig's", "[generate][golden]") {
  constexpr auto bash = etcli::completion_script<etcli::shell::bash, tree_b>();
  constexpr auto zsh  = etcli::completion_script<etcli::shell::zsh, tree_b>();
  constexpr auto fish = etcli::completion_script<etcli::shell::fish, tree_b>();
  check("b.tool.bash", "tree-b/tool.bash", {}, bash.view());
  check("b._tool", "tree-b/_tool", {}, zsh.view());
  check("b.tool.fish", "tree-b/tool.fish", {}, fish.view());

  constexpr auto hidden_bash = etcli::completion_script<etcli::shell::bash, tree_b, with_hidden>();
  constexpr auto hidden_zsh  = etcli::completion_script<etcli::shell::zsh, tree_b, with_hidden>();
  constexpr auto hidden_fish = etcli::completion_script<etcli::shell::fish, tree_b, with_hidden>();
  check("b.hidden.tool.bash", "tree-b/hidden.tool.bash", {}, hidden_bash.view());
  check("b.hidden._tool", "tree-b/hidden._tool", {}, hidden_zsh.view());
  check("b.hidden.tool.fish", "tree-b/hidden.tool.fish", {}, hidden_fish.view());

  constexpr auto lean_bash = etcli::completion_script<etcli::shell::bash, tree_b, without_deprecated>();
  constexpr auto lean_fish = etcli::completion_script<etcli::shell::fish, tree_b, without_deprecated>();
  check("b.nodeprecated.tool.bash", "tree-b/nodeprecated.tool.bash", {}, lean_bash.view());
  check("b.nodeprecated.tool.fish", "tree-b/nodeprecated.tool.fish", {}, lean_fish.view());
}

TEST_CASE("tree B's man pages equal etcli-zig's", "[generate][golden]") {
  // The pages of the root, of `group` and of `group run`: etcli-zig writes one
  // for each, and `man_pages` writes them in this order, depth first.
  constexpr auto root_page = etcli::man_page<tree_b, "", docs_b>();
  constexpr auto group     = etcli::man_page<tree_b, "group", docs_b>();
  constexpr auto leaf      = etcli::man_page<tree_b, "group run", docs_b>();
  check("b.tool.1", "tree-b/tool.1", environment_wording, root_page.view());
  check("b.tool-group.1", "tree-b/tool-group.1", environment_wording, group.view());
  check("b.tool-group-run.1", "tree-b/tool-group-run.1", environment_wording, leaf.view());
  constexpr auto hidden = etcli::man_page<tree_b, "", docs_b, man_hidden>();
  check("b.hidden.tool.1", "tree-b/hidden.tool.1", environment_wording, hidden.view());
  constexpr auto titled = etcli::man_page<tree_b, "", docs_b, man_titled>();
  check("b.titled.tool.8", "tree-b/titled.tool.8", environment_wording, titled.view());
}

TEST_CASE("tree B's schemas equal etcli-zig's", "[generate][golden]") {
  constexpr auto plain  = etcli::schema_json<tree_b, docs_b>();
  constexpr auto hidden = etcli::schema_json<tree_b, docs_b, schema_hidden>();
  constexpr auto nested = etcli::schema_json<tree_b, docs_b, schema_tree>();
  constexpr auto lean   = etcli::schema_json<tree_b, docs_b, schema_lean>();
  check("b.tool.schema.json", "tree-b/tool.schema.json", {}, plain.view());
  check("b.hidden.tool.schema.json", "tree-b/hidden.tool.schema.json", {}, hidden.view());
  check("b.tool.schema.tree.json", "tree-b/tool.schema.tree.json", {}, nested.view());
  check("b.lean.tool.schema.json", "tree-b/lean.tool.schema.json", {}, lean.view());
}
