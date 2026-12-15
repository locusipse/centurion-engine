// @file foreign_renderer.t.cpp
// @brief Proof that a consumer can render its OWN help format from an etcli
// declaration, without forking the library or changing it.
//
// This exists because of a concrete constraint discovered in etcli's first
// real consumer. planar's `src/lib/cli` is under a byte-for-byte help-text
// parity contract with its Zig reference binaries, held until its M10 cutover:
// its tests shell the reference binary and diff `--help` output exactly.
// planar's format is nothing like etcli's — `USAGE:` / `FLAGS:` /
// `POSITIONAL ARGUMENTS:` in caps, type names in parentheses, `default=`
// annotations, an em-dash before descriptions.
//
// So the question that decides whether etcli can be adopted there is not "is
// etcli's help text good", it is: **is the declaration surface sufficient for
// somebody else to render their own?** If it is, a consumer takes etcli's
// declaration, validation, parsing, and typed results, and keeps whatever
// renderer their contract requires. If it is not, adopting etcli means
// accepting etcli's layout, which for planar would mean breaking a gate.
//
// The renderer below is written the way that consumer would write it — using
// only exported declaration types, no `detail`, nothing added to the library
// for its benefit — and asserted against bytes captured from the real
// `planar task done --help`. It is a fixture, not a dependency: nothing here
// shells planar or requires it to exist.
#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// Finding 1: planar's real help strings do not fit etcli's DEFAULT capacity
// profile. Its `task done` summary is 60 characters and one flag description is
// 51, against a default `max_text_` of 32. That is not a defect in either
// project — it is what the advanced tier exists for (ADR 0005's two-tier
// `capacities` NTTP) — but it is a concrete thing a consumer must do on day
// one, and it fails loudly at compile time rather than truncating, which is the
// behavior ADR 0002 requires.
constexpr etcli::capacities planar_caps{
    .max_text_    = 96,
    .max_options_ = 16,
};

using planar_cli = etcli::declaration_profile<planar_caps>;

// planar's `task done`, declared with etcli's vocabulary.
constexpr auto task_tree = planar_cli::cmd({
    .name_        = "task",
    .summary_     = "Task operations",
    .subcommands_ = planar_cli::subcommands(planar_cli::cmd({
        .name_    = "done",
        .summary_ = "Mark a task as done (single-arg form; Go supports variadic).",
        // Finding 2: etcli REFUSES a declared `default_value_` on a set_true /
        // set_false / count option — the action already determines the default,
        // so declaring one is redundant at best and contradictory at worst
        // (`coherent_defaults`). planar's help nonetheless PRINTS
        // `default=false` for exactly those flags. The resolution is that the
        // consumer derives the annotation from the action, below, rather than
        // etcli relaxing a rule that is correct.
        .options_ = planar_cli::options(
            planar_cli::opt({.long_name_ = "--scope", .value_ = etcli::value_kind::text, .action_ = etcli::option_action::set}),
            planar_cli::opt({.long_name_   = "--force",
                             .description_ = "Override active-claim guard and flip status anyway.",
                             .value_       = etcli::value_kind::boolean,
                             .action_      = etcli::option_action::set_true}),
            planar_cli::opt(
                {.long_name_ = "--json", .value_ = etcli::value_kind::boolean, .action_ = etcli::option_action::set_true})),
        .positionals_ =
            planar_cli::positionals(planar_cli::pos({.name_ = "task-id", .value_ = etcli::value_kind::text, .required_ = true})),
    })),
});

static_assert(etcli::valid(task_tree));

constexpr std::size_t done_index = 1;

// --- the consumer's renderer ----------------------------------------------
//
// Everything below reads only the exported declaration surface. The layout
// constants are the consumer's own, as they should be: etcli has no opinion
// about a format it does not produce.

constexpr std::size_t flag_column       = 22;
constexpr std::size_t positional_column = 16;

// planar names value kinds its own way — `(string)`, not etcli's `<text>`.
// A consumer owning its format owns its vocabulary too.
constexpr auto planar_type_name(etcli::value_kind value) -> std::string_view {
  switch (value) {
  case etcli::value_kind::boolean:
    return "bool";
  case etcli::value_kind::signed_integer:
  case etcli::value_kind::unsigned_integer:
    return "int";
  case etcli::value_kind::floating:
    return "float";
  case etcli::value_kind::duration:
  case etcli::value_kind::text:
  case etcli::value_kind::path:
  case etcli::value_kind::choice:
    return "string";
  }
  return "string";
}

template <etcli::capacities Caps>
auto render_planar_help(etcli::command_tree<Caps> const& tree, std::size_t command) -> std::string {
  auto const& node = tree.nodes_.at(command);

  // The invocation path, walked through the same parent_ chain etcli's own
  // renderer uses — public data, not a private helper.
  std::vector<std::string_view> path;
  for (std::size_t index = command; index != etcli::npos; index = tree.nodes_.at(index).parent_) {
    path.emplace_back(tree.nodes_.at(index).name_.view());
  }
  std::ranges::reverse(path);
  auto const invocation = [&path] {
    std::string joined;
    for (std::size_t index = 0; index < path.size(); ++index) {
      if (index > 0) {
        joined += ' ';
      }
      joined += path[index];
    }
    return joined;
  }();

  std::string out;
  out += invocation;
  out += "\n\n  ";
  out += node.summary_.view();
  out += "\n\nUSAGE:\n  ";
  out += invocation;
  if (node.option_count_ > 0) {
    out += " [flags]";
  }
  for (std::size_t index = 0; index < node.positional_count_; ++index) {
    out += " <";
    out += node.positionals_.at(index).name_.view();
    out += '>';
  }
  out += '\n';

  if (node.option_count_ > 0) {
    out += "\nFLAGS:\n";
    for (std::size_t index = 0; index < node.option_count_; ++index) {
      auto const& option = node.options_.at(index);
      auto const  name   = option.long_name_.view();
      out += "  ";
      out += name;
      out.append(name.size() < flag_column ? flag_column - name.size() : 1, ' ');
      out += '(';
      out += planar_type_name(option.value_);
      out += ')';
      // The default annotation, derived rather than declared — see finding 2.
      if (option.action_ == etcli::option_action::set_true) {
        out += " default=false";
      } else if (option.action_ == etcli::option_action::set_false) {
        out += " default=true";
      } else if (!option.default_value_.empty()) {
        out += " default=";
        out += option.default_value_.view();
      }
      if (!option.description_.empty()) {
        out += " \xe2\x80\x94 ";
        out += option.description_.view();
      }
      out += '\n';
    }
  }

  if (node.positional_count_ > 0) {
    out += "\nPOSITIONAL ARGUMENTS:\n";
    for (std::size_t index = 0; index < node.positional_count_; ++index) {
      auto const& positional = node.positionals_.at(index);
      auto const  label      = std::format("<{}>", positional.name_.view());
      out += "  ";
      out += label;
      out.append(label.size() < positional_column ? positional_column - label.size() : 1, ' ');
      out += '(';
      out += planar_type_name(positional.value_);
      out += ")\n";
    }
  }

  return out;
}

} // namespace

TEST_CASE("a consumer can render a foreign help format from an etcli tree", "[foreign][render]") {
  // Bytes captured from `planar task done --help` (rdrsss/planar, branch
  // rewrite/cpp26, zig reference binary). Reproduced here as a fixture so this
  // test never depends on planar being present.
  constexpr std::string_view expected = "task done\n"
                                        "\n"
                                        "  Mark a task as done (single-arg form; Go supports variadic).\n"
                                        "\n"
                                        "USAGE:\n"
                                        "  task done [flags] <task-id>\n"
                                        "\n"
                                        "FLAGS:\n"
                                        "  --scope               (string)\n"
                                        "  --force               (bool) default=false \xe2\x80\x94 Override active-claim "
                                        "guard and flip status anyway.\n"
                                        "  --json                (bool) default=false\n"
                                        "\n"
                                        "POSITIONAL ARGUMENTS:\n"
                                        "  <task-id>       (string)\n";

  REQUIRE(render_planar_help(task_tree, done_index) == expected);
}

TEST_CASE("the same tree still parses and renders etcli's own way", "[foreign][render]") {
  // The point of the previous test is that a consumer's renderer is additive,
  // not a replacement: the declaration is still a normal etcli tree, still
  // parses, and still renders etcli's layout for anyone who wants it.
  std::array<std::string_view, 3> tokens{"done", "--force", "42"};
  auto const                      arguments = etcli::borrowed_arguments::from_arguments(tokens);
  auto const                      state     = etcli::parse<task_tree>(arguments);

  REQUIRE_FALSE(state.failed());
  REQUIRE(state.command_index() == done_index);
  REQUIRE(state.option_present(done_index, 1));
  // Positionals are not inherited, so they are addressed by slot alone — no
  // command index, unlike options.
  REQUIRE(state.positional_present(0));
  REQUIRE(state.positional_value(0) == "42");

  std::array<char, 512> buffer{};
  etcli::text_sink      sink{buffer};
  REQUIRE_FALSE(etcli::render_help(task_tree, done_index, sink).truncated_);
  REQUIRE(sink.view().starts_with("Mark a task as done"));
}
