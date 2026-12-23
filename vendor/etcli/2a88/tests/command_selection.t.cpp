#include <catch2/catch_test_macros.hpp>

import std;
import etcli;

namespace {

// ---------------------------------------------------------------------------
// A representative nested command tree authored root-to-leaf. Command aliases at
// two levels let the alias-invariance of the canonical path be checked directly.
//
// Pre-order layout:
//   index 0: tool          (root, alias "cli")
//   index 1: remote        (child of tool)
//   index 2: add           (child of remote, alias "create")
//   index 3: run           (child of tool, alias "execute")
// ---------------------------------------------------------------------------

constexpr auto tree = etcli::cmd({
    .name_        = "tool",
    .summary_     = "A representative command tree",
    .aliases_     = etcli::command_aliases("cli"),
    .subcommands_ = etcli::subcommands(etcli::cmd({
                                           .name_        = "remote",
                                           .summary_     = "Manage remotes",
                                           .subcommands_ = etcli::subcommands(etcli::cmd({
                                               .name_    = "add",
                                               .summary_ = "Add a remote",
                                               .aliases_ = etcli::command_aliases("create"),
                                           })),
                                       }),
                                       etcli::cmd({
                                           .name_    = "run",
                                           .summary_ = "Run a target",
                                           .aliases_ = etcli::command_aliases("execute"),
                                       })),
});

static_assert(etcli::valid(tree));
static_assert(tree.count_ == 4);
static_assert(tree.nodes_[0].name_.view() == "tool" && tree.nodes_[0].parent_ == etcli::npos);
static_assert(tree.nodes_[1].name_.view() == "remote" && tree.nodes_[1].parent_ == 0);
static_assert(tree.nodes_[2].name_.view() == "add" && tree.nodes_[2].parent_ == 1);
static_assert(tree.nodes_[3].name_.view() == "run" && tree.nodes_[3].parent_ == 0);

// Build a cursor over a caller-owned token span and run selection, returning the
// whole outcome plus the cursor's final index so a single constant-evaluated
// helper can assert both the selection and the cursor position.
template <auto const& Tree>
consteval auto select(std::span<std::string_view const> tokens) {
  auto const             arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor cursor{arguments};
  auto const             outcome = etcli::select_command<Tree>(cursor);
  struct probe {
    decltype(outcome) selection_;
    std::size_t       cursor_index_;
    std::size_t       cursor_remaining_;
  };
  return probe{outcome, cursor.index(), cursor.remaining()};
}

// --- Root only: no subcommand token ---------------------------------------
constexpr std::array<std::string_view, 0> no_tokens{};
constexpr auto                            root_only = select<tree>(no_tokens);
static_assert(root_only.selection_.index() == 0);
static_assert(root_only.selection_.depth() == 0);
static_assert(root_only.selection_.stop() == etcli::selection_stop::exhausted);
static_assert(!root_only.selection_.stopped_at_token());
static_assert(root_only.selection_.path().size() == 1);
static_assert(root_only.selection_.path()[0].view() == "tool");
static_assert(root_only.cursor_index_ == 0);

// --- Single-level match ----------------------------------------------------
constexpr std::array<std::string_view, 1> run_tokens{"run"};
constexpr auto                            single = select<tree>(run_tokens);
static_assert(single.selection_.index() == 3);
static_assert(single.selection_.depth() == 1);
static_assert(single.selection_.stop() == etcli::selection_stop::exhausted);
static_assert(single.selection_.path().size() == 2);
static_assert(single.selection_.path()[0].view() == "tool");
static_assert(single.selection_.path().leaf().view() == "run");
static_assert(single.cursor_index_ == 1);

// --- Multi-level nested match ----------------------------------------------
constexpr std::array<std::string_view, 2> nested_tokens{"remote", "add"};
constexpr auto                            nested = select<tree>(nested_tokens);
static_assert(nested.selection_.index() == 2);
static_assert(nested.selection_.depth() == 2);
static_assert(nested.selection_.stop() == etcli::selection_stop::exhausted);
static_assert(nested.selection_.path().size() == 3);
static_assert(nested.selection_.path()[0].view() == "tool");
static_assert(nested.selection_.path()[1].view() == "remote");
static_assert(nested.selection_.path().leaf().view() == "add");
static_assert(nested.cursor_index_ == 2);

// --- Alias match yields the identical canonical path -----------------------
constexpr std::array<std::string_view, 2> alias_tokens{"remote", "create"};
constexpr auto                            aliased = select<tree>(alias_tokens);
static_assert(aliased.selection_.index() == 2);
static_assert(aliased.selection_.path() == nested.selection_.path());
// The runtime-derived path equals the consteval derive_path of the same node.
static_assert(aliased.selection_.path() == etcli::derive_path(tree.nodes_, 2));

// --- A token that is not a subcommand stops selection cleanly --------------
constexpr std::array<std::string_view, 2> stop_tokens{"remote", "--force"};
constexpr auto                            stopped = select<tree>(stop_tokens);
static_assert(stopped.selection_.index() == 1); // stopped at "remote"
static_assert(stopped.selection_.depth() == 1);
static_assert(stopped.selection_.stop() == etcli::selection_stop::non_command_token);
static_assert(stopped.selection_.stopped_at_token());
static_assert(stopped.selection_.path().leaf().view() == "remote");
static_assert(stopped.cursor_index_ == 1); // cursor left at "--force"
static_assert(stopped.cursor_remaining_ == 1);

// An unknown leading token stops immediately at the root.
constexpr std::array<std::string_view, 1> unknown_tokens{"nope"};
constexpr auto                            unknown = select<tree>(unknown_tokens);
static_assert(unknown.selection_.index() == 0);
static_assert(unknown.selection_.stop() == etcli::selection_stop::non_command_token);
static_assert(unknown.cursor_index_ == 0); // cursor untouched

} // namespace

TEST_CASE("selection with no subcommand token resolves the root", "[parser][selection]") {
  std::array<std::string_view, 0> const tokens{};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 0);
  REQUIRE(outcome.depth() == 0);
  REQUIRE(outcome.stop() == etcli::selection_stop::exhausted);
  REQUIRE(outcome.path().size() == 1);
  REQUIRE(outcome.path().leaf().view() == "tool");
  REQUIRE(cursor.exhausted());
}

TEST_CASE("selection matches a single-level command", "[parser][selection]") {
  std::array<std::string_view, 1> const tokens{"run"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 3);
  REQUIRE(outcome.depth() == 1);
  REQUIRE(outcome.path().leaf().view() == "run");
  REQUIRE(cursor.index() == 1);
  REQUIRE(cursor.exhausted());
}

TEST_CASE("selection descends a multi-level nested command", "[parser][selection]") {
  std::array<std::string_view, 2> const tokens{"remote", "add"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 2);
  REQUIRE(outcome.depth() == 2);
  REQUIRE(outcome.path().size() == 3);
  REQUIRE(outcome.path()[0].view() == "tool");
  REQUIRE(outcome.path()[1].view() == "remote");
  REQUIRE(outcome.path().leaf().view() == "add");
  REQUIRE(cursor.index() == 2);
}

TEST_CASE("an alias selects the same node and canonical path as its name", "[parser][selection][alias]") {
  std::array<std::string_view, 2> const by_name{"remote", "add"};
  std::array<std::string_view, 2> const by_alias{"remote", "create"};
  auto const                            name_args  = etcli::borrowed_arguments::from_arguments(by_name);
  auto const                            alias_args = etcli::borrowed_arguments::from_arguments(by_alias);
  etcli::argument_cursor                name_cursor{name_args};
  etcli::argument_cursor                alias_cursor{alias_args};

  auto const by_name_outcome  = etcli::select_command<tree>(name_cursor);
  auto const by_alias_outcome = etcli::select_command<tree>(alias_cursor);

  REQUIRE(by_alias_outcome.index() == by_name_outcome.index());
  // Canonical: the path stores "add" regardless of which spelling was typed.
  REQUIRE(by_alias_outcome.path() == by_name_outcome.path());
  REQUIRE(by_alias_outcome.path().leaf().view() == "add");
}

TEST_CASE("a non-command token stops selection and leaves the cursor in place", "[parser][selection][stop]") {
  std::array<std::string_view, 2> const tokens{"remote", "--force"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 1);
  REQUIRE(outcome.stop() == etcli::selection_stop::non_command_token);
  REQUIRE(outcome.stopped_at_token());
  REQUIRE(outcome.path().leaf().view() == "remote");
  // The cursor is positioned exactly at the token that stopped the walk.
  REQUIRE(cursor.index() == 1);
  REQUIRE_FALSE(cursor.exhausted());
  REQUIRE(cursor.peek() == "--force");
}

TEST_CASE("an unknown leading token stops at the root without consuming it", "[parser][selection][stop]") {
  std::array<std::string_view, 1> const tokens{"nope"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 0);
  REQUIRE(outcome.depth() == 0);
  REQUIRE(outcome.stop() == etcli::selection_stop::non_command_token);
  REQUIRE(cursor.index() == 0);
  REQUIRE(cursor.peek() == "nope");
}

TEST_CASE("selection on an exhausted cursor resolves the root", "[parser][selection][edge]") {
  std::array<std::string_view, 1> const tokens{"run"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
  etcli::argument_cursor                cursor{arguments};
  (void)cursor.advance(); // exhaust the cursor before selecting

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(cursor.exhausted());
  REQUIRE(outcome.index() == 0);
  REQUIRE(outcome.stop() == etcli::selection_stop::exhausted);
  REQUIRE(outcome.path().leaf().view() == "tool");
}

TEST_CASE("a child alias yields the root-canonical path", "[parser][selection][alias]") {
  // The root is implicit — the program name is never a selection token — so the
  // first token names a child. "execute" (an alias of "run") selects the run node
  // whose canonical path is still rooted at "tool".
  std::array<std::string_view, 1> const by_alias{"execute"};
  auto const                            arguments = etcli::borrowed_arguments::from_arguments(by_alias);
  etcli::argument_cursor                cursor{arguments};

  auto const outcome = etcli::select_command<tree>(cursor);

  REQUIRE(outcome.index() == 3);
  REQUIRE(outcome.path() == etcli::derive_path(tree.nodes_, 3));
  REQUIRE(outcome.path()[0].view() == "tool");
  REQUIRE(outcome.path().leaf().view() == "run");
}

TEST_CASE("the root is implicit: a token naming the root does not match a child", "[parser][selection][edge]") {
  // The program name is not a selection token, so the root command is never
  // re-selected by a token. A leading token equal to the root's own name or
  // alias is simply not a child, so selection stops at the root and leaves the
  // token for the later parse stage.
  for (std::string_view const spelling : {std::string_view{"tool"}, std::string_view{"cli"}}) {
    std::array<std::string_view, 1> const tokens{spelling};
    auto const                            arguments = etcli::borrowed_arguments::from_arguments(tokens);
    etcli::argument_cursor                cursor{arguments};

    auto const outcome = etcli::select_command<tree>(cursor);

    REQUIRE(outcome.index() == 0);
    REQUIRE(outcome.depth() == 0);
    REQUIRE(outcome.stop() == etcli::selection_stop::non_command_token);
    REQUIRE(cursor.index() == 0);
    REQUIRE(cursor.peek() == spelling);
  }
}
