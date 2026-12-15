/// @file etcli-parser.cppm
/// @brief Select a command by walking the argument tokens.
///
/// select_command returns a command_selection with the reason the walk stopped. The caller
/// decides whether the stop is an error.

export module etcli:parser;

import :names;
import :declaration;
import :input;
import :option_grammar;
import std;

// ---------------------------------------------------------------------------
// Runtime command selection
//
// This partition is the second Milestone-2 (allocation-free parser core) stage:
// it consumes the borrowed input layer (`:input`) and the frozen declaration
// tree (`:declaration`) and produces the *matched command* — the deepest command
// node the argv tokens select — plus that node's canonical, alias-invariant path.
// It performs no option, positional, value, or typed-result parsing; those are
// later Milestone-2/3 tasks. A selection outcome is a value (@ref
// etcli::command_selection), never an exception, in keeping with tech-spec
// invariant 7 (parse failures are values).
//
// The design follows the tech-spec "Runtime parser / State machine": the walk is
// linear in token count times a bounded per-level lookup, keeps only a current
// command index and a token cursor, and never recurses proportionally to input.
// Two accepted invariants are load-bearing here:
//
//   * ADR 0002 (stack-only runtime): selection performs no dynamic allocation.
//     It walks the compile-time tree by index and compares borrowed
//     `std::string_view` tokens against fixed-string names; the only mutable
//     state is the caller's cursor and a fixed-size @ref etcli::command_path.
//   * ADR 0005 (hybrid declaration): the tree is threaded as an `auto` non-type
//     template parameter, so @ref etcli::select_command specializes on the
//     concrete tree *value*. The canonical path reuses the frozen pre-order,
//     parent-indexed model of the `:names` partition (the same parent-walk
//     @ref etcli::derive_path performs), so a runtime-selected node yields a
//     path identical to the one `derive_path` derives at compile time.
//
// Matching rule (deterministic; documented so later grammar work can build on
// it): from the current command, the next token is matched against each direct
// child. Canonical command names are tested first, in pre-order (declaration)
// order; command aliases are tested second, in child-then-alias declaration
// order. The first match wins, the cursor advances, and selection descends into
// that child. Because declaration validation (`:validation`) already enforces
// unique command names and distinct generated names, at most one child can match
// any token for a valid tree, so this ordering is a deterministic tie-breaker,
// not a semantic choice.
//
// Stop conditions (both normal, neither an error here): selection stops when the
// cursor is exhausted, or when the next token is not a subcommand of the current
// node (an option, `--`, a positional, or an unknown command). A leaf command
// invoked with its own arguments is the common second case. The reason is
// reported as a minimal, structured @ref etcli::selection_stop signal and the
// cursor is left at the first unconsumed token, so the later parse-error stage
// (roadmap slug `parse-errors`) can decide whether an unconsumed token is an
// error in context and format it. This partition never formats a diagnostic.
//
// Deferred: command-versus-positional precedence when a single token could
// satisfy either is a Milestone-4 grammar concern (roadmap slug
// `grammar-precedence`); here a token that is not a child command simply stops
// selection. Abbreviated or case-folded command names are likewise out of scope.
//
// Two selections live here. `select_command` is the staged one described above:
// it takes command words from the front of the stream and stops at the first
// token that is not one. `parse` does not use it. With command words allowed
// anywhere before `--` (`tool -v copy a.txt --force`), the command is not known
// until the stream has been read, so `parse` calls `detail::resolve_command`,
// which reads the whole stream once, takes every command word, and records where
// the words were so the option and positional readers can step over them. An
// option of a command already on the path that takes a value keeps its value
// from being read as a command word (`tool --profile copy copy`); an option of a
// command not yet reached is not known at that point, and is read as a flag.
// ---------------------------------------------------------------------------

namespace etcli {

namespace detail {

// The concrete command-node type carried by a declaration tree value threaded as
// a non-type template parameter. Used to size the canonical path result from the
// tree's own text capacity without a separate template argument.
template <auto Tree>
using selection_node = typename std::remove_cvref_t<decltype(Tree.nodes_)>::value_type;

// The text capacity of a selection tree's command names.
template <auto Tree>
inline constexpr std::size_t selection_capacity = node_name_capacity<selection_node<Tree>>;

// Find the direct child of @p parent that a token selects, or `npos` for none.
// Canonical names are tested first (pre-order), then aliases (child-then-alias
// order), so an exact command name always beats an alias. Walking the pre-order
// node table by parent index visits children in declaration order.
template <auto Tree>
[[nodiscard]] constexpr auto matching_child(std::size_t parent, std::string_view token) -> std::size_t {
  auto const count = Tree.size();
  for (std::size_t index = 0; index < count; ++index) {
    auto const& node = Tree.nodes_[index];
    if (node.parent_ == parent && node.name_.view() == token) {
      return index;
    }
  }
  for (std::size_t index = 0; index < count; ++index) {
    auto const& node = Tree.nodes_[index];
    if (node.parent_ != parent) {
      continue;
    }
    for (std::size_t alias = 0; alias < node.aliases_.size(); ++alias) {
      if (node.aliases_[alias].view() == token) {
        return index;
      }
    }
  }
  return npos;
}

// The nearest of the canonical names and aliases of the children of @p parent
// (visible children only, in declaration order, each name before its aliases) to
// @p word, or an empty view when none is within edit distance 2. The first in
// that order wins a tie. A hidden command is never offered, for the reason a
// hidden option is not (SPEC-ERR-3). The view points into the tree.
template <auto Tree>
[[nodiscard]] constexpr auto nearest_command(std::size_t parent, std::string_view word) -> std::string_view {
  std::string_view best{};
  std::size_t      best_distance = suggestion_bound + 1;
  auto const       consider      = [&](std::string_view candidate) {
    auto const distance = bounded_edit_distance<suggestion_capacity<Tree>>(word, candidate, suggestion_bound);
    if (distance < best_distance) {
      best_distance = distance;
      best          = candidate;
    }
  };
  for (std::size_t index = 0; index < Tree.size(); ++index) {
    auto const& child = Tree.nodes_[index];
    if (child.parent_ != parent || child.visibility_ == visibility::hidden) {
      continue;
    }
    consider(child.name_.view());
    for (std::size_t alias = 0; alias < child.aliases_.size(); ++alias) {
      consider(child.aliases_[alias].view());
    }
  }
  return best;
}

// Derive a node's canonical, root-first path from the compile-time tree at
// runtime. Because @ref derive_path is `constexpr` (not `consteval`), the runtime
// selector reuses that single parent-walk directly instead of maintaining a
// parallel reimplementation, so the compile-time and runtime paths agree
// segment-for-segment by construction. A path deeper than @p MaxDepth is flagged
// rather than truncated, matching the declaration-side overflow contract; an
// index of `npos` (an empty tree) yields an empty path.
template <auto Tree, std::size_t MaxDepth>
[[nodiscard]] constexpr auto canonical_path(std::size_t index) -> command_path<selection_capacity<Tree>, MaxDepth> {
  return derive_path<MaxDepth>(Tree.nodes_, index);
}

// The number of path segments the deepest command in the tree needs: one per
// node from that command up to the root. Computed from the frozen pre-order
// table so a selection path capacity can be defaulted from the tree itself and
// can never silently under-size the deepest canonical path.
template <auto Tree>
[[nodiscard]] consteval auto tree_path_depth() -> std::size_t {
  std::size_t deepest = 0;
  for (std::size_t index = 0; index < Tree.size(); ++index) {
    std::size_t length  = 0;
    std::size_t current = index;
    while (current != npos) {
      ++length;
      current = Tree.nodes_[current].parent_;
    }
    deepest = length > deepest ? length : deepest;
  }
  return deepest;
}

// The default selection-path depth for a tree: the larger of the simple-tier
// default and the tree's actual maximum depth, so a default-tier caller can
// never under-size the path, while a shallow tree keeps the simple-tier depth
// (and therefore the same `command_path` type the general `derive_path` default
// produces).
template <auto Tree>
inline constexpr std::size_t selection_path_depth =
    tree_path_depth<Tree>() > default_path_depth ? tree_path_depth<Tree>() : default_path_depth;

// Whether an option-shaped token takes the token after it as its value, judged
// against the options of the command at @p current and its ancestors only. A
// long option without an attached `=value` takes one when its action does; a
// short cluster does when its last character is a value-taking option with
// nothing of the cluster left over. An unknown spelling takes none: the option
// reader reports it later, against the command finally selected.
template <auto Tree>
[[nodiscard]] constexpr auto token_takes_next_value(std::size_t current, std::string_view token) -> bool {
  if (token.starts_with("--")) {
    if (token.find('=') != std::string_view::npos) {
      return false;
    }
    auto const match = resolve_long_option<Tree>(current, token);
    return match.matched() && !match.negated_ &&
           option_takes_value(effective_action(Tree.nodes_[match.command_index_].options_[match.option_index_]));
  }
  std::string_view const cluster = token.substr(1);
  for (std::size_t position = 0; position < cluster.size(); ++position) {
    auto const match = resolve_short_option<Tree>(current, cluster[position]);
    if (!match.matched()) {
      return false;
    }
    if (option_takes_value(effective_action(Tree.nodes_[match.command_index_].options_[match.option_index_]))) {
      return position + 1 == cluster.size();
    }
  }
  return false;
}

} // namespace detail

/**
 * @brief Why command selection stopped descending the tree.
 *
 * Both reasons are normal outcomes, not errors: a leaf command reached with the
 * cursor exhausted stops as `exhausted`, and a command followed by its own
 * options or positionals stops as `non_command_token`. The distinction is the
 * minimal, structured signal the later parse-error stage uses to decide whether
 * an unconsumed token is an error in the surrounding context; this layer formats
 * nothing.
 */
export enum class selection_stop {
  exhausted,         ///< No tokens remained; the selected command is final.
  non_command_token, ///< The next token is not a subcommand of the selected command.
};

/**
 * @brief The outcome of selecting a command from a token stream.
 *
 * A value type recording which pre-order node the tokens selected, its depth, why
 * the walk stopped, and the node's canonical, alias-invariant path. It owns no
 * runtime storage beyond a fixed-capacity @ref command_path and never references
 * the input tokens, so it is safe to copy and outlives the cursor. Data members
 * precede the accessors per the project layout convention.
 *
 * @tparam Capacity Character capacity of each stored path segment.
 * @tparam MaxDepth Maximum representable path depth.
 */
export template <std::size_t Capacity = default_name_capacity, std::size_t MaxDepth = default_path_depth>
struct command_selection {
  /** @brief Pre-order index of the selected command, or `npos` for an empty tree. */
  std::size_t index_{npos};
  /** @brief Depth of the selected command: zero for the root, one for its children. */
  std::size_t depth_{};
  /** @brief Why the walk stopped descending. */
  selection_stop stop_{selection_stop::exhausted};
  /** @brief The selected command's canonical, root-first path. */
  command_path<Capacity, MaxDepth> path_{};
  /**
   * @brief The nearest visible name or alias of a child of the selected command to the token it stopped at.
   *
   * Set only when @ref stop_ is `selection_stop::non_command_token` and a
   * spelling lies within edit distance 2 of that token (SPEC-ERR-3): the
   * canonical names and aliases of the selected command's children, in
   * declaration order, never a hidden one. A view into the declaration tree,
   * which outlives the selection; empty otherwise. `unknown_command_error`
   * carries it into the error.
   */
  std::string_view suggestion_{};

  /**
   * @brief The pre-order index of the selected command.
   * @return The node index, or `npos` when the tree held no commands.
   */
  [[nodiscard]] constexpr auto index() const -> std::size_t {
    return index_;
  }

  /**
   * @brief The depth of the selected command.
   * @return Zero for the root, one for a direct child, and so on.
   */
  [[nodiscard]] constexpr auto depth() const -> std::size_t {
    return depth_;
  }

  /**
   * @brief The reason selection stopped.
   * @return `selection_stop::exhausted` or `selection_stop::non_command_token`.
   */
  [[nodiscard]] constexpr auto stop() const -> selection_stop {
    return stop_;
  }

  /**
   * @brief Whether an unconsumed, non-command token remains at the cursor.
   * @return True when the walk stopped on a token that was not a subcommand.
   */
  [[nodiscard]] constexpr auto stopped_at_token() const -> bool {
    return stop_ == selection_stop::non_command_token;
  }

  /**
   * @brief The selected command's canonical path.
   * @return The root-first path; alias-invariant because it stores canonical
   *         names regardless of which spelling was typed.
   */
  [[nodiscard]] constexpr auto path() const -> command_path<Capacity, MaxDepth> const& {
    return path_;
  }

  /**
   * @brief The suggestion for the token selection stopped at.
   * @return The nearest visible child spelling within edit distance 2, or an empty view.
   */
  [[nodiscard]] constexpr auto suggestion() const -> std::string_view {
    return suggestion_;
  }

  /**
   * @brief Compare two selections by their contents.
   * @return True when index, depth, stop reason, suggestion, and path all match.
   */
  constexpr auto operator==(command_selection const&) const -> bool = default;
};

/**
 * @brief Select the command a token stream names within a declaration tree.
 *
 * Starting at the root, the next cursor token is matched against the current
 * command's direct children — canonical names first, then aliases (see the
 * partition overview for the exact precedence). On a match the cursor advances
 * and selection descends; the walk stops when the cursor is exhausted or the next
 * token is not a subcommand. The returned `command_selection` reports the
 * selected node index, its depth, why the walk stopped, and its canonical path,
 * which is identical whether a canonical name or an alias was typed at each level.
 *
 * On return the cursor is positioned at the first unconsumed token: for
 * `selection_stop::non_command_token` that token is the one that stopped the
 * walk (available through the cursor for the later parse-error and option stages),
 * and for `selection_stop::exhausted` the cursor is exhausted. A next token
 * that is not a subcommand is not an error here; classifying it is deferred to the
 * parse-error stage.
 *
 * @tparam Tree The declaration tree value, threaded as a non-type template
 *         parameter (ADR 0005). Its command names and aliases are matched.
 * @tparam MaxDepth Maximum representable path depth. Defaults to the larger of the
 *         simple-tier depth and @p Tree's own deepest command path, so a default
 *         caller can never under-size the canonical path. A `static_assert`
 *         rejects an explicit @p MaxDepth smaller than that depth rather than
 *         truncating the path silently.
 * @param cursor The token cursor; consumed up to the first unconsumed token and
 *        left positioned there.
 * @return The matched command, its canonical path, and the stop reason. Performs
 *         no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxDepth = detail::selection_path_depth<Tree>>
[[nodiscard]] constexpr auto select_command(argument_cursor& cursor)
    -> command_selection<detail::selection_capacity<Tree>, MaxDepth> {
  static_assert(MaxDepth >= detail::tree_path_depth<Tree>(),
                "etcli select_command: MaxDepth is smaller than the tree's deepest command "
                "path; the canonical path would silently truncate. Increase MaxDepth (its "
                "default already sizes itself from the tree).");
  command_selection<detail::selection_capacity<Tree>, MaxDepth> result{};

  if (Tree.size() == 0) {
    return result;
  }

  std::size_t current = 0;
  std::size_t depth   = 0;
  auto        stop    = selection_stop::exhausted;
  while (!cursor.exhausted()) {
    auto const child = detail::matching_child<Tree>(current, cursor.peek());
    if (child == npos) {
      stop = selection_stop::non_command_token;
      break;
    }
    (void)cursor.advance();
    current = child;
    ++depth;
  }

  result.index_ = current;
  result.depth_ = depth;
  result.stop_  = stop;
  if (stop == selection_stop::non_command_token) {
    result.suggestion_ = detail::nearest_command<Tree>(current, cursor.peek());
  }
  result.path_ = detail::canonical_path<Tree, MaxDepth>(current);
  return result;
}

namespace detail {

// The outcome of resolving the command path over a whole stream: the selection
// and the argv index of each command word taken, in order.
template <std::size_t Capacity, std::size_t MaxDepth>
struct resolution {
  command_selection<Capacity, MaxDepth> selection_{};
  std::array<std::size_t, MaxDepth>     words_{};
  std::size_t                           word_count_{};

  [[nodiscard]] constexpr auto words() const -> std::span<std::size_t const> {
    return std::span<std::size_t const>{words_.data(), word_count_};
  }
};

// Resolve the command path over the stream from @p cursor (taken by value: the
// caller's cursor is not moved). Reads to the end of the stream or to the first
// `--` or help token, whichever comes first, so a command word after either is
// not a command word. See the partition overview.
template <auto Tree, std::size_t MaxDepth>
[[nodiscard]] constexpr auto resolve_command(argument_cursor cursor) -> resolution<selection_capacity<Tree>, MaxDepth> {
  static_assert(MaxDepth >= tree_path_depth<Tree>(),
                "etcli parse: MaxDepth is smaller than the tree's deepest command path; the canonical path "
                "would silently truncate. Increase MaxDepth (its default already sizes itself from the tree).");
  resolution<selection_capacity<Tree>, MaxDepth> result{};
  if (Tree.size() == 0) {
    return result;
  }

  std::size_t current   = 0;
  std::size_t depth     = 0;
  bool        saw_other = false;
  while (!cursor.exhausted()) {
    std::string_view const token = cursor.peek();
    if (token == "--" || token == "--help" || token == "-h") {
      saw_other = true;
      break;
    }
    std::size_t const index = cursor.index();
    (void)cursor.advance();
    if (!is_option_token(token)) {
      auto const child = matching_child<Tree>(current, token);
      if (child != npos) {
        result.words_[result.word_count_++] = index;
        current                             = child;
        ++depth;
      } else {
        saw_other = true;
      }
      continue;
    }
    saw_other = true;
    if (!cursor.exhausted() && token_takes_next_value<Tree>(current, token)) {
      (void)cursor.advance();
    }
  }

  result.selection_.index_ = current;
  result.selection_.depth_ = depth;
  result.selection_.stop_  = saw_other ? selection_stop::non_command_token : selection_stop::exhausted;
  result.selection_.path_  = canonical_path<Tree, MaxDepth>(current);
  return result;
}

// A cursor over the stream with the command words taken out, which is the tail
// the option and positional readers see: `tool task --name add` with `task` and
// `add` words reads as `--name` alone, so `--name` finds no value. `index()` is
// still the argv index, so errors name the token the caller typed.
class tail_cursor {
  argument_cursor*             _inner;
  std::span<std::size_t const> _words;
  std::size_t                  _next_word{0};

  constexpr auto settle() -> void {
    while (!_inner->exhausted() && _next_word < _words.size() && _inner->index() == _words[_next_word]) {
      (void)_inner->advance();
      ++_next_word;
    }
  }

public:
  constexpr tail_cursor(argument_cursor& inner, std::span<std::size_t const> words) : _inner{&inner}, _words{words} {
    settle();
  }

  [[nodiscard]] constexpr auto exhausted() const -> bool {
    return _inner->exhausted();
  }

  [[nodiscard]] constexpr auto index() const -> std::size_t {
    return _inner->index();
  }

  [[nodiscard]] constexpr auto peek() const -> std::string_view {
    return _inner->peek();
  }

  constexpr auto advance() -> std::string_view {
    std::string_view const token = _inner->advance();
    settle();
    return token;
  }
};

} // namespace detail

} // namespace etcli
