/// @file etcli-option-grammar.cppm
/// @brief Recognize long options, short clusters and their values.
///
/// parse_options records occurrences and returns grammar failures in the error field of
/// option_parse.

export module etcli:option_grammar;

import :names;
import :declaration;
import :input;
import :conversion;
import std;

// ---------------------------------------------------------------------------
// Option token grammar
//
// This partition is the third Milestone-2 (allocation-free parser core) stage.
// It runs after command selection (`:parser`, roadmap slug `command-selection`)
// has identified the selected command node: the staged `parse_options` starts at
// the first non-command token, and `parse` reads every option of the line through
// the same reader, stepping over the command words it has already resolved. From there it recognizes and *structurally* parses
// the option token forms declared by product-spec "Runtime parsing" and tech-spec "Runtime parser / Option forms":
//
//   * long options: `--name`, `--name=value`, and `--name value`;
//   * short options: `-s`, attached `-svalue`, and separate `-s value`;
//   * boolean short bundles: `-abc` == `-a -b -c`;
//   * `--flag=true` and `--flag=false` on a flag, and `--no-flag` on a negatable one;
//   * `--help` and `-h` as a token of their own, which end the read with a help
//     outcome; and
//   * the `--` end-of-options terminator.
//
// The stage is deliberately *grammar only*. It emits a bounded sequence of
// structured occurrences — which declared option matched, and the raw borrowed
// value view when the form carried one — and a first structured error signal for
// the later parse-error stage (roadmap slug `parse-errors`) to classify and
// format. It does not convert values to typed results, apply set/append/count
// semantics, enforce constraints or validators, handle positionals, or render
// anything; those are done by later stages (`apply_option_action` converts values
// and applies the action, `result_from` builds the typed result). Presence and values are raw here:
// every stored value is a `std::string_view` aliasing the caller's argv storage.
//
// Two accepted invariants are load-bearing:
//
//   * ADR 0002 (stack-only runtime): parsing performs no dynamic allocation. The
//     occurrence sequence lives in a caller-templated, fixed-capacity
//     @ref etcli::option_parse array; occurrence overflow is a structured
//     @ref etcli::option_error_kind::capacity_exceeded error, never a growth
//     (tech-spec invariant 5). Option matching walks the selected command's
//     declared options by index and compares borrowed views; there is no string
//     map and no heap.
//   * ADR 0005 (hybrid declaration): the tree is threaded as an `auto` non-type
//     template parameter, so @ref etcli::parse_options specializes on the
//     concrete tree value and reads the selected command's options directly from
//     the frozen pre-order table by index.
//
// Grammar decisions (documented where the specs left a conventional choice):
//
//   * Value-taking vs. flag. An option takes a value exactly when its action is
//     `set` or `append`; `count`, `set_true`, and `set_false` take none. This is
//     the same partition the declaration validator draws (`coherent_actions`:
//     count/set_true/set_false are the "boolean" actions), so the grammar and the
//     declaration rules agree by construction. Exposed as
//     @ref etcli::option_takes_value so later stages reuse one definition.
//   * Boolean bundle with an embedded value-taker follows the conventional
//     GNU-style rule: within `-abc...`, flag short options are consumed
//     left-to-right; the first value-taking short option ends the cluster and the
//     *remainder of the cluster* is its attached value (`-ovalue`, or `-abovalue`
//     with a,b flags and o value-taking). If the value-taker is last with no
//     remainder (`-abo`), the next whole token is its separate value (`-abo val`).
//   * `--` (exactly two dashes) terminates option recognition: it is consumed,
//     @ref etcli::option_parse::terminated_ is set, and the cursor is left at
//     the first token *after* it. Everything from there is positional/passthrough
//     for the later stages; this stage consumes none of it.
//   * `--name=` — an `=` with an empty right-hand side on a value-taking option —
//     is an *empty value*, not a missing one: the occurrence records
//     `has_value_ == true` with an empty `value_` view. A flag long option
//     spelled with any `=` (`--flag=x` or `--flag=`) is an
//     @ref etcli::option_error_kind::unexpected_value.
//   * `-` alone (a single dash) is conventionally a positional (POSIX stdin), not
//     an option: option recognition stops and leaves it at the cursor. A token is
//     an option candidate only when it is at least two characters and begins with
//     `-`.
//   * A *separate* value — `--name value`, `-s value`, or a value-taking short
//     option that ends a bundle (`-abo value`) — consumes the NEXT WHOLE TOKEN
//     unconditionally, whatever it looks like. This follows the conventional GNU
//     `required_argument` rule: the token after a value-taking option is its value
//     even when it is option-shaped (`--output -x` binds `-x`) or is the `--`
//     terminator (`--output --` binds the literal `--`). The value slot is
//     positional by construction, so a following option-shaped token is a value
//     here and is never re-recognized as an option or honored as a terminator.
//     Only a value-taking option that ends the input with no following token is a
//     @ref etcli::option_error_kind::missing_value.
//
// Inherited options (roadmap slug `positional-inherited`): a token at the
// selected command is matched against that command's own options and each
// ancestor's options, walking `parent_` up to the root. An inherited option is
// declared *once* at an ancestor (ADR 0006): the declaration validator
// (`unique_path_option_names`) rejects, at compile time, any visible option
// spelling that would collide across levels along an invocation path, so for a
// valid tree a spelling resolves to *exactly one* declaring command on the path.
// There is no child-wins shadowing; the walk is a plain unique-match lookup, and
// the order in which levels are visited carries no precedence meaning because at
// most one level can match. Because a match may land on an ancestor, each
// @ref etcli::option_occurrence records *both* the command that owns the matched
// option (@ref etcli::option_occurrence::command_index_) and the option's index
// within that command, so a later typed-conversion stage can recover the exact
// declaration regardless of the level it was inherited from. The ancestry walk is
// a single bounded index cursor (`current = parent_`); it allocates nothing and
// never recurses.
//
// Scope handed to later stages: the cursor is left at the first positional (or the
// post-`--` tail); the occurrence sequence and the structured error are the seam
// the parse-error and typed-conversion stages consume. Assigning that positional
// tail to the selected command's declared positionals is the sibling
// `:positional_grammar` partition's job.
// ---------------------------------------------------------------------------

namespace etcli {

/**
 * @brief The default maximum number of option occurrences one parse records.
 *
 * Dimensions the fixed-capacity occurrence array of `option_parse` when no
 * explicit bound is supplied. Overriding it selects a different bounded capacity;
 * exceeding the active bound is a structured
 * `option_error_kind::capacity_exceeded` error, never a growth.
 */
export inline constexpr std::size_t default_max_occurrences = 32;

/**
 * @brief Whether an option action consumes a value at the token-grammar level.
 *
 * `set` and `append` bind a value; `count`, `set_true`, and `set_false` are
 * valueless boolean actions. This mirrors the declaration validator's
 * value/action coherence rule, so a declaration the validator accepts is parsed
 * with the same value expectation here.
 *
 * @param action The declared option action.
 * @return True when a following attached or separate value belongs to the option.
 */
export constexpr auto option_takes_value(option_action action) -> bool {
  return action == option_action::set || action == option_action::append;
}

/**
 * @brief The classification of a token-level option grammar failure.
 *
 * This stage records the *first* failure as a structured value for the later
 * parse-error stage (roadmap slug `parse-errors`) to map onto a diagnostic
 * category and format; this stage renders no prose. `none` means the parse
 * carried no error.
 */
export enum class option_error_kind {
  none,                 ///< No option-grammar error occurred.
  unknown_long_option,  ///< A `--name` token matched no declared option.
  unknown_short_option, ///< A `-s` cluster character matched no declared option.
  missing_value,        ///< A value-taking option ended the input with no value.
  unexpected_value,     ///< A flag long option was given an attached `=value` other than `=true` or `=false` on `set_true`.
  unknown_choice,       ///< A choice option's value is not one of its candidates.
  rejected_value,       ///< The option's validator rejected a value.
  capacity_exceeded     ///< More occurrences appeared than the bound can hold.
};

/**
 * @brief A single structurally parsed option occurrence.
 *
 * Records which declared option matched and the raw, borrowed value view when the
 * form carried one. A match may be inherited from an ancestor command, so the
 * option is identified by the *pair* (@ref command_index_, @ref option_index_):
 * the pre-order index of the command that declares the matched option and the
 * option's index within that command's local option array. For a locally declared
 * option @ref command_index_ equals the selected command's index; for an inherited
 * one it names the ancestor. @ref has_value_ distinguishes a genuinely valueless
 * flag from an empty attached value (`--name=`), which the empty @ref value_ alone
 * could not. The value is a borrowed view into the caller's argv storage
 * (tech-spec invariant 4); it is valid only for that storage's lifetime. Typed
 * conversion and the set/append/count semantics are not applied here:
 * `apply_option_action` does that and `result_from` builds the typed result.
 * Data members precede the accessors per the project layout convention.
 */
export struct option_occurrence {
  /** @brief Pre-order index of the command that declares the matched option, or `npos`. */
  std::size_t command_index_{npos};
  /** @brief Index of the matched option within its declaring command's local options, or `npos`. */
  std::size_t option_index_{npos};
  /** @brief Zero-based argv token index at which the occurrence began. */
  std::size_t token_index_{};
  /** @brief The raw, borrowed value view; empty when @ref has_value_ is false or the value is empty. */
  std::string_view value_{};
  /** @brief Whether the form supplied a value (true even for an empty `--name=`). */
  bool has_value_{false};
  /** @brief Whether the generated canonical negation spelling matched. */
  bool negated_{false};

  /**
   * @brief The pre-order index of the command that declares the matched option.
   * @return The declaring command's index (the selected command for a local
   *         option, an ancestor for an inherited one), or `npos` when unset.
   */
  [[nodiscard]] constexpr auto command_index() const -> std::size_t {
    return command_index_;
  }

  /**
   * @brief The matched option's index within its declaring command's local options.
   * @return The option index, or `npos` when unset.
   */
  [[nodiscard]] constexpr auto option_index() const -> std::size_t {
    return option_index_;
  }

  /**
   * @brief The argv token index where the occurrence began.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The raw, borrowed value view.
   * @return The value; empty when none was supplied or the supplied value was empty.
   */
  [[nodiscard]] constexpr auto value() const -> std::string_view {
    return value_;
  }

  /**
   * @brief Whether the occurrence carried a value.
   * @return True when a value was supplied, including an empty `--name=` value.
   */
  [[nodiscard]] constexpr auto has_value() const -> bool {
    return has_value_;
  }

  /**
   * @brief Whether the generated canonical negation spelling matched.
   * @return True only for an opted-in `--no-<canonical-name>` occurrence.
   */
  [[nodiscard]] constexpr auto negated() const -> bool {
    return negated_;
  }

  /**
   * @brief Compare two occurrences by their contents.
   * @return True when declaring identity, token index, value, value-presence,
   *         and generated-negation state all match.
   */
  constexpr auto operator==(option_occurrence const&) const -> bool = default;
};

/**
 * @brief The first structured option-grammar error, or `option_error_kind::none`.
 *
 * A minimal value carrying only what the later parse-error stage needs to
 * classify and format: the failure kind, the offending argv token index and
 * borrowed token view, the offending short-option character for short-cluster
 * failures (`no_short_name` otherwise), and — for a failure on an option that
 * *did* resolve to a declaration (a matched-option error such as
 * `option_error_kind::missing_value` or `option_error_kind::unexpected_value`)
 * — the pre-order index of the command that declares the offending option and the
 * option's index within that command. Those two indices stay `npos` for a
 * failure with no single owning option (an unknown option, whose spelling matched
 * nothing, or a capacity overflow, which concerns the occurrence container rather
 * than one declaration), so a later stage can name the option exactly when, and
 * only when, one applies. Data members precede the accessors.
 */
export struct option_error {
  /** @brief The failure classification; `option_error_kind::none` when no error occurred. */
  option_error_kind kind_{option_error_kind::none};
  /** @brief The argv token index of the offending token. */
  std::size_t token_index_{};
  /** @brief The offending token, borrowed from caller storage. */
  std::string_view token_{};
  /** @brief The offending short-option character, or `no_short_name` when not applicable. */
  char short_name_{no_short_name};
  /**
   * @brief Pre-order index of the command declaring the offending option, or
   *        `npos` when no single option owns the failure.
   *
   * Set for a matched-option error (`option_error_kind::missing_value` or
   * `option_error_kind::unexpected_value`); it names the declaring command,
   * which may be an inherited ancestor. Stays `npos` for an unknown-option or
   * capacity failure.
   */
  std::size_t command_index_{npos};
  /**
   * @brief Index of the offending option within its declaring command's local
   *        options, or `npos` when no single option owns the failure.
   */
  std::size_t option_index_{npos};
  /**
   * @brief Index of the candidate nearest to the offending value, or `npos`.
   *
   * Set only for `option_error_kind::unknown_choice`, and then only when a
   * candidate lies within edit distance 2 of the value. It indexes the candidates
   * of the option that @ref command_index_ and @ref option_index_ name.
   */
  std::size_t suggestion_index_{npos};
  /**
   * @brief The long spelling nearest an unknown long option, or empty.
   *
   * Set only for `option_error_kind::unknown_long_option`, and then only when a
   * visible option's spelling lies within edit distance 2 of the text before any
   * `=` (SPEC-ERR-3). A view into the declaration tree.
   */
  std::string_view suggestion_{};
  /**
   * @brief The short name nearest an unknown short option, or `no_short_name`.
   *
   * Set only for `option_error_kind::unknown_short_option`, when a visible
   * option with a short name exists within edit distance 2 (SPEC-ERR-3).
   */
  char suggestion_short_{no_short_name};
  /**
   * @brief What the validator said about a rejected value, or empty.
   *
   * Set only for `option_error_kind::rejected_value`: the message the validator
   * returned, which outlives the parse (SPEC-OPT-15).
   */
  std::string_view message_{};

  /**
   * @brief The error classification.
   * @return The failure kind, or `option_error_kind::none`.
   */
  [[nodiscard]] constexpr auto kind() const -> option_error_kind {
    return kind_;
  }

  /**
   * @brief The argv token index of the offending token.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The offending token view.
   * @return The borrowed token that triggered the error.
   */
  [[nodiscard]] constexpr auto token() const -> std::string_view {
    return token_;
  }

  /**
   * @brief The offending short-option character.
   * @return The character for a short-cluster failure, or `no_short_name`.
   */
  [[nodiscard]] constexpr auto short_name() const -> char {
    return short_name_;
  }

  /**
   * @brief The declaring command of the offending option.
   * @return The pre-order command index for a matched-option error, or `npos`
   *         when no single option owns the failure.
   */
  [[nodiscard]] constexpr auto command_index() const -> std::size_t {
    return command_index_;
  }

  /**
   * @brief The offending option's index within its declaring command.
   * @return The option index for a matched-option error, or `npos` when no
   *         single option owns the failure.
   */
  [[nodiscard]] constexpr auto option_index() const -> std::size_t {
    return option_index_;
  }

  /**
   * @brief Whether this value records a failure.
   * @return True when @ref kind_ is not `option_error_kind::none`.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return kind_ != option_error_kind::none;
  }

  /**
   * @brief Compare two error signals by their contents.
   * @return True when kind, token index, token, short name, the declaring
   *         command and option indices, and the suggestions all match.
   */
  constexpr auto operator==(option_error const&) const -> bool = default;
};

/**
 * @brief The outcome of parsing a command's option tokens.
 *
 * A value type owning a fixed-capacity sequence of @ref option_occurrence plus a
 * logical count, the first structured @ref option_error, and whether a `--`
 * terminator was consumed. It performs no dynamic allocation and borrows no
 * storage of its own beyond the value views inside its occurrences (which alias
 * caller argv storage). Data members precede the accessors.
 *
 * @tparam MaxOccurrences Fixed capacity of the occurrence sequence.
 */
export template <std::size_t MaxOccurrences = default_max_occurrences>
struct option_parse {
  /** @brief Occurrence storage; only the first @ref count_ entries are valid. */
  std::array<option_occurrence, MaxOccurrences> occurrences_{};
  /** @brief Number of valid occurrences. */
  std::size_t count_{};
  /** @brief The first structured error, or a `option_error_kind::none` value. */
  option_error error_{};
  /** @brief Whether a bare `--` terminator was consumed. */
  bool terminated_{false};
  /** @brief Whether a `--help` or `-h` token ended the walk. */
  bool help_requested_{false};

  /**
   * @brief The number of recorded occurrences.
   * @return The occurrence count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Whether no occurrences were recorded.
   * @return True when @ref count_ is zero.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return count_ == 0;
  }

  /**
   * @brief Access one recorded occurrence.
   * @param index Zero-based position; must be less than @ref count_.
   * @return The occurrence at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> option_occurrence const& {
    return occurrences_.at(index);
  }

  /**
   * @brief A borrowed view over the recorded occurrences.
   * @return A span covering the first @ref count_ occurrences.
   */
  [[nodiscard]] constexpr auto occurrences() const -> std::span<option_occurrence const> {
    return std::span<option_occurrence const>{occurrences_.data(), count_};
  }

  /**
   * @brief Whether a token-level grammar error was recorded.
   * @return True when @ref error_ records a failure.
   */
  [[nodiscard]] constexpr auto has_error() const -> bool {
    return error_.failed();
  }

  /**
   * @brief The first structured grammar error.
   * @return The error signal; `option_error_kind::none` when parsing succeeded.
   */
  [[nodiscard]] constexpr auto error() const -> option_error const& {
    return error_;
  }

  /**
   * @brief Whether option recognition stopped on a `--` terminator.
   * @return True when a bare `--` was consumed and the tail is positional.
   */
  [[nodiscard]] constexpr auto terminated() const -> bool {
    return terminated_;
  }

  /**
   * @brief Whether a `--help` or `-h` token ended the walk.
   * @return True when the walk stopped on a help token; nothing after it was read.
   */
  [[nodiscard]] constexpr auto help_requested() const -> bool {
    return help_requested_;
  }

  /**
   * @brief Compare two parses by their contents.
   * @return True when occurrences, count, error, terminator and help state all match.
   */
  constexpr auto operator==(option_parse const&) const -> bool = default;
};

namespace detail {

// Find the selected command's local option whose canonical long name or one of
// its long aliases equals @p spelling (which includes the leading "--"), or
// `npos` for none. Walks the declared options by index; there is no string map.
template <typename Command>
[[nodiscard]] constexpr auto find_long_option(Command const& command, std::string_view spelling) -> std::size_t {
  for (std::size_t index = 0; index < command.option_count_; ++index) {
    auto const& option = command.options_[index];
    if (option.long_name_.view() == spelling) {
      return index;
    }
    for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
      if (option.aliases_[alias].view() == spelling) {
        return index;
      }
    }
  }
  return npos;
}

// Find the selected command's local option whose short name equals @p character,
// or `npos` for none. Options without a short name (`no_short_name`) never
// match, so a `-\0`-style token cannot alias one.
template <typename Command>
[[nodiscard]] constexpr auto find_short_option(Command const& command, char character) -> std::size_t {
  for (std::size_t index = 0; index < command.option_count_; ++index) {
    auto const& option = command.options_[index];
    if (option.short_name_ != no_short_name && option.short_name_ == character) {
      return index;
    }
  }
  return npos;
}

// Whether a token is a candidate option: at least two characters beginning with
// '-'. This excludes "-" alone (a positional) and the empty token; "--" is a
// candidate here but is intercepted as the terminator before this is consulted.
[[nodiscard]] constexpr auto is_option_token(std::string_view token) -> bool {
  return token.size() >= 2 && token.front() == '-';
}

// A resolved option match: the pre-order index of the command that declares the
// matched option and the option's index within that command's local options, or
// {npos, npos} for no match anywhere along the selected command's ancestry.
struct option_match {
  std::size_t command_index_{npos};
  std::size_t option_index_{npos};
  bool        negated_{false};

  [[nodiscard]] constexpr auto matched() const -> bool {
    return option_index_ != npos;
  }
};

// Resolve a long spelling against the selected command and each ancestor,
// walking `parent_` up to the root and returning the single declaring command.
// For a valid tree (ADR 0006, `unique_path_option_names`) at most one level
// declares the spelling, so this is a unique-match lookup, not a precedence
// tie-break. The walk is a single bounded index cursor; it allocates nothing and
// never recurses.
template <auto Tree>
[[nodiscard]] constexpr auto resolve_long_option(std::size_t command_index, std::string_view spelling) -> option_match {
  // Declared canonical names and aliases have precedence over generated forms.
  std::size_t current = command_index;
  while (current != npos) {
    auto const local = find_long_option(Tree.nodes_[current], spelling);
    if (local != npos) {
      return option_match{.command_index_ = current, .option_index_ = local};
    }
    current = Tree.nodes_[current].parent_;
  }

  current = command_index;
  while (current != npos) {
    auto const& command = Tree.nodes_[current];
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option    = command.options_[index];
      auto const  canonical = option.long_name_.view();
      if (option.negatable_ && spelling.starts_with("--no-") && canonical.starts_with("--") &&
          spelling.substr(5) == canonical.substr(2)) {
        return option_match{.command_index_ = current, .option_index_ = index, .negated_ = true};
      }
    }
    current = Tree.nodes_[current].parent_;
  }
  return {};
}

// Resolve a short-option character against the selected command and each
// ancestor, with the same unique-match ancestry walk as @ref resolve_long_option:
// for a valid tree at most one level declares the short name.
template <auto Tree>
[[nodiscard]] constexpr auto resolve_short_option(std::size_t command_index, char character) -> option_match {
  std::size_t current = command_index;
  while (current != npos) {
    auto const local = find_short_option(Tree.nodes_[current], character);
    if (local != npos) {
      return option_match{.command_index_ = current, .option_index_ = local};
    }
    current = Tree.nodes_[current].parent_;
  }
  return {};
}

// The character capacity of a tree's stored text: the bound on every candidate a
// suggestion compares against.
template <auto Tree>
inline constexpr std::size_t suggestion_capacity = std::remove_cvref_t<decltype(Tree.nodes_[0].name_)>::capacity();

// Edit distances at or below this give a suggestion (SPEC-ERR-3).
inline constexpr std::size_t suggestion_bound = 2;

// The nearest of the long spellings (canonical names, then aliases, of each
// visible option) of the selected command's ancestors, root first, then its own,
// to @p spelling, or an empty view when none is within `suggestion_bound`. The
// first in that order wins a tie. A hidden option is never offered: help does not
// list it, so an error must not reveal it.
template <auto Tree>
[[nodiscard]] constexpr auto nearest_long_option(std::size_t command_index, std::string_view spelling) -> std::string_view {
  std::array<std::size_t, Tree.nodes_.size()> chain{};
  std::size_t                                 depth = 0;
  for (auto current = command_index; current != npos && depth < chain.size(); current = Tree.nodes_[current].parent_) {
    chain[depth++] = current;
  }
  std::string_view best{};
  std::size_t      best_distance = suggestion_bound + 1;
  auto const       consider      = [&](std::string_view candidate) {
    auto const distance = bounded_edit_distance<suggestion_capacity<Tree>>(spelling, candidate, suggestion_bound);
    if (distance < best_distance) {
      best_distance = distance;
      best          = candidate;
    }
  };
  for (auto position = depth; position-- > 0;) {
    auto const& command = Tree.nodes_[chain[position]];
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_[index];
      if (option.visibility_ == visibility::hidden) {
        continue;
      }
      consider(option.long_name_.view());
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        consider(option.aliases_[alias].view());
      }
    }
  }
  return best;
}

// The short name of the first visible option, ancestors root first and then the
// selected command's own, whose `-x` form is within `suggestion_bound` of `-` and
// @p character, or `no_short_name`. Two characters apart by at most one
// substitution, so any visible short form qualifies and the first one wins.
template <auto Tree>
[[nodiscard]] constexpr auto nearest_short_option(std::size_t command_index, char character) -> char {
  std::array<std::size_t, Tree.nodes_.size()> chain{};
  std::size_t                                 depth = 0;
  for (auto current = command_index; current != npos && depth < chain.size(); current = Tree.nodes_[current].parent_) {
    chain[depth++] = current;
  }
  std::array<char, 2> const typed{'-', character};
  char                      best          = no_short_name;
  std::size_t               best_distance = suggestion_bound + 1;
  for (auto position = depth; position-- > 0;) {
    auto const& command = Tree.nodes_[chain[position]];
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_[index];
      if (option.visibility_ == visibility::hidden || option.short_name_ == no_short_name) {
        continue;
      }
      std::array<char, 2> const candidate{'-', option.short_name_};
      auto const                distance = bounded_edit_distance<suggestion_capacity<Tree>>(
          std::string_view{typed.data(), typed.size()}, std::string_view{candidate.data(), candidate.size()}, suggestion_bound);
      if (distance < best_distance) {
        best_distance = distance;
        best          = option.short_name_;
      }
    }
  }
  return best;
}

} // namespace detail

namespace detail {

// A sink that stores nothing: the staged `parse_options` never collects plain
// tokens, it stops at the first one.
struct no_plain_tokens {};

// The one reader of option syntax. `parse_options` runs it over a cursor and
// stops at the first plain token; `parse` runs it over the tail that remains
// after the command words are taken out, keeps going past plain tokens, and
// hands them to @p plain. Both therefore accept the same option forms, the same
// boolean forms, the same help token and the same choice check.
//
// @tparam Interleaved False stops at the first non-option token and leaves it at
//         the cursor; true consumes it into @p plain and goes on, and after a
//         `--` consumes every remaining token into @p plain.
template <auto Tree, std::size_t MaxOccurrences, bool Interleaved, typename Cursor, typename Plain>
constexpr auto read_options(std::size_t command_index, Cursor& cursor, option_parse<MaxOccurrences>& result, Plain& plain)
    -> void {
  if (command_index >= Tree.size()) {
    return;
  }

  // Record one occurrence, or flag capacity exhaustion. Returns false when the
  // bound is full so the caller stops the walk. The (command_index, option_index)
  // pair identifies the declaring command, which may be an inherited ancestor.
  auto push = [&result](std::size_t owner_command, std::size_t option_index, std::size_t token_index, std::string_view value,
                        bool has_value, std::string_view token, bool negated = false) -> bool {
    if (result.count_ >= MaxOccurrences) {
      result.error_ = option_error{.kind_        = option_error_kind::capacity_exceeded,
                                   .token_index_ = token_index,
                                   .token_       = token,
                                   .short_name_  = no_short_name};
      return false;
    }
    result.occurrences_[result.count_] = option_occurrence{.command_index_ = owner_command,
                                                           .option_index_  = option_index,
                                                           .token_index_   = token_index,
                                                           .value_         = value,
                                                           .has_value_     = has_value,
                                                           .negated_       = negated};
    ++result.count_;
    return true;
  };

  // Push a value an option takes. A choice option's value must be one of its
  // candidates, and that is decided here, as the value is read, so the error is
  // met in token order with the other option errors. The option's validator, when
  // it has one, then sees the value, still before any conversion (SPEC-PARSE-26);
  // a value either check refuses is not recorded.
  auto push_value = [&result, &push](option_match const& match, std::size_t token_index, std::size_t value_index,
                                     std::string_view value, std::string_view token, char short_name) -> bool {
    auto const& option = Tree.nodes_[match.command_index_].options_[match.option_index_];
    if (option.value_ == value_kind::choice) {
      auto const checked = check_choice(value, option.completion_);
      if (!checked.member_) {
        result.error_ = option_error{.kind_             = option_error_kind::unknown_choice,
                                     .token_index_      = value_index,
                                     .token_            = value,
                                     .short_name_       = short_name,
                                     .command_index_    = match.command_index_,
                                     .option_index_     = match.option_index_,
                                     .suggestion_index_ = checked.suggestion_};
        return false;
      }
    }
    if (option.validator_ != nullptr) {
      if (auto const rejection = option.validator_(value); rejection.has_value()) {
        result.error_ = option_error{.kind_          = option_error_kind::rejected_value,
                                     .token_index_   = value_index,
                                     .token_         = value,
                                     .short_name_    = short_name,
                                     .command_index_ = match.command_index_,
                                     .option_index_  = match.option_index_,
                                     .message_       = *rejection};
        return false;
      }
    }
    return push(match.command_index_, match.option_index_, token_index, value, true, token);
  };

  while (!cursor.exhausted()) {
    std::string_view const token = cursor.peek();

    // `--` terminates option recognition; consume it and stop.
    if (token == "--") {
      std::size_t const token_index = cursor.index();
      (void)cursor.advance();
      result.terminated_ = true;
      if constexpr (Interleaved) {
        plain.terminated_at(token_index);
        while (!cursor.exhausted()) {
          std::size_t const index = cursor.index();
          plain.store(index, cursor.advance());
        }
      }
      break;
    }

    // `--help` and `-h` as tokens of their own end the walk: nothing after them
    // is read, so an error that comes later never hides the request. A separate
    // value never reaches this test, because the option that takes it consumes
    // it below.
    if (token == "--help" || token == "-h") {
      (void)cursor.advance();
      result.help_requested_ = true;
      break;
    }

    // A non-option token (positional, including "-" alone) stops the staged walk
    // and is collected by the interleaved one.
    if (!detail::is_option_token(token)) {
      if constexpr (Interleaved) {
        std::size_t const index = cursor.index();
        plain.store(index, cursor.advance());
        continue;
      } else {
        break;
      }
    }

    std::size_t const token_index = cursor.index();
    (void)cursor.advance();

    if (token.starts_with("--")) {
      // Long option: split an attached `=value` from the spelling.
      auto const             equals         = token.find('=');
      bool const             attached       = equals != std::string_view::npos;
      std::string_view const spelling       = attached ? token.substr(0, equals) : token;
      std::string_view const attached_value = attached ? token.substr(equals + 1) : std::string_view{};

      auto const match = detail::resolve_long_option<Tree>(command_index, spelling);
      if (!match.matched()) {
        result.error_ = option_error{.kind_        = option_error_kind::unknown_long_option,
                                     .token_index_ = token_index,
                                     .token_       = token,
                                     .short_name_  = no_short_name,
                                     .suggestion_  = detail::nearest_long_option<Tree>(command_index, spelling)};
        break;
      }

      auto const& option = Tree.nodes_[match.command_index_].options_[match.option_index_];
      if (match.negated_) {
        if (attached) {
          result.error_ = option_error{.kind_          = option_error_kind::unexpected_value,
                                       .token_index_   = token_index,
                                       .token_         = token,
                                       .short_name_    = no_short_name,
                                       .command_index_ = match.command_index_,
                                       .option_index_  = match.option_index_};
          break;
        }
        if (!push(match.command_index_, match.option_index_, token_index, {}, false, token, true)) {
          break;
        }
        continue;
      }
      if (option_takes_value(effective_action(option))) {
        if (attached) {
          // `--name=value` (or `--name=` for an empty value).
          if (!push_value(match, token_index, token_index, attached_value, token, no_short_name)) {
            break;
          }
        } else if (cursor.exhausted()) {
          // `--name` at end of input with no separate value token.
          result.error_ = option_error{.kind_          = option_error_kind::missing_value,
                                       .token_index_   = token_index,
                                       .token_         = token,
                                       .short_name_    = no_short_name,
                                       .command_index_ = match.command_index_,
                                       .option_index_  = match.option_index_};
          break;
        } else {
          // `--name value`: the next whole token is the value.
          std::size_t const      value_index = cursor.index();
          std::string_view const value       = cursor.advance();
          if (!push_value(match, token_index, value_index, value, token, no_short_name)) {
            break;
          }
        }
      } else {
        // A flag long option takes no value, except that a `set_true` option
        // accepts `=true` and `=false`. Any other attached text is unexpected.
        if (attached) {
          bool const boolean_text = attached_value == "true" || attached_value == "false";
          if (effective_action(option) != option_action::set_true || !boolean_text) {
            result.error_ = option_error{.kind_          = option_error_kind::unexpected_value,
                                         .token_index_   = token_index,
                                         .token_         = token,
                                         .short_name_    = no_short_name,
                                         .command_index_ = match.command_index_,
                                         .option_index_  = match.option_index_};
            break;
          }
          if (!push(match.command_index_, match.option_index_, token_index, attached_value, true, token)) {
            break;
          }
          continue;
        }
        if (!push(match.command_index_, match.option_index_, token_index, std::string_view{}, false, token)) {
          break;
        }
      }
      continue;
    }

    // Short cluster: everything after the single leading '-'.
    std::string_view const cluster = token.substr(1);
    bool                   stop    = false;
    for (std::size_t position = 0; position < cluster.size(); ++position) {
      char const character = cluster[position];
      auto const match     = detail::resolve_short_option<Tree>(command_index, character);
      if (!match.matched()) {
        result.error_ = option_error{.kind_             = option_error_kind::unknown_short_option,
                                     .token_index_      = token_index,
                                     .token_            = token,
                                     .short_name_       = character,
                                     .suggestion_short_ = detail::nearest_short_option<Tree>(command_index, character)};
        stop          = true;
        break;
      }

      auto const& option = Tree.nodes_[match.command_index_].options_[match.option_index_];
      if (option_takes_value(effective_action(option))) {
        // The remainder of the cluster is the attached value; if none remains the
        // next whole token is a separate value.
        std::string_view const remainder = cluster.substr(position + 1);
        if (!remainder.empty()) {
          if (!push_value(match, token_index, token_index, remainder, token, character)) {
            stop = true;
          }
          break;
        }
        if (cursor.exhausted()) {
          result.error_ = option_error{.kind_          = option_error_kind::missing_value,
                                       .token_index_   = token_index,
                                       .token_         = token,
                                       .short_name_    = character,
                                       .command_index_ = match.command_index_,
                                       .option_index_  = match.option_index_};
          stop          = true;
          break;
        }
        std::size_t const      value_index = cursor.index();
        std::string_view const value       = cursor.advance();
        if (!push_value(match, token_index, value_index, value, token, character)) {
          stop = true;
        }
        break;
      }

      // Flag short option: record it and continue the bundle.
      if (!push(match.command_index_, match.option_index_, token_index, std::string_view{}, false, token)) {
        stop = true;
        break;
      }
    }
    if (stop) {
      break;
    }
  }
}

} // namespace detail

/**
 * @brief Structurally parse a selected command's option tokens.
 *
 * This is the staged reader: it consumes option tokens from the cursor's
 * current token until a positional token, the `--` terminator, a `--help` or
 * `-h` token, exhausted input, or the first grammar error. It is the stage
 * `parse` does not call as such: `parse` reads options and positionals
 * interleaved with command words over the whole stream, using the same token
 * reader, so this function and `parse` accept the same option forms and differ
 * only in where an option may stand.
 *
 * Each option token is matched against the selected command's own options first
 * and then, on no local match, against each ancestor's options up to the root,
 * resolving to the single declaring command (ADR 0006 forbids cross-level
 * spelling collisions, so the match is unique); every recognized long option,
 * short option, or short bundle element is recorded as an `option_occurrence`
 * naming the declaring command and option and its raw borrowed value (if any). A
 * `set_true` option also takes `=true` and `=false`. The value of a `choice`
 * option is checked against its candidates as it is read. See the partition
 * overview for the exact inheritance and long/short/bundle/`--`/`--name=`/`-`
 * rules.
 *
 * On return the cursor rests at the first unconsumed token: the first positional,
 * the token after a consumed `--` (with `option_parse::terminated_` set), the
 * token after a help token (with `option_parse::help_requested_` set), or —
 * when an error stopped the walk — the token after the offending one, since the
 * offending option token is always consumed before its error is recorded (and a
 * consumed separate value is past too). The first error is reported structurally
 * through `option_parse::error_` for the later parse-error stage; this function
 * formats nothing and throws nothing.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005); the option set of one of its nodes is matched.
 * @tparam MaxOccurrences Fixed capacity of the recorded occurrence sequence.
 * @param command_index Pre-order index of the selected command whose options,
 *        together with its ancestors' inherited options, apply (from
 *        `command_selection::index`).
 * @param cursor The token cursor; consumed up to the first unconsumed token and
 *        left positioned there.
 * @return The recorded occurrences, first structured error, and terminator and
 *         help state. Performs no dynamic allocation.
 */
export template <auto Tree, std::size_t MaxOccurrences = default_max_occurrences>
[[nodiscard]] constexpr auto parse_options(std::size_t command_index, argument_cursor& cursor) -> option_parse<MaxOccurrences> {
  option_parse<MaxOccurrences> result{};
  detail::no_plain_tokens      none{};
  detail::read_options<Tree, MaxOccurrences, false>(command_index, cursor, result, none);
  return result;
}

} // namespace etcli
