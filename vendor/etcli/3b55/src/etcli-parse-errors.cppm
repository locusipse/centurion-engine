/// @file etcli-parse-errors.cppm
/// @brief Translate parser failures to a common diagnostic representation.
///
/// to_parse_error maps option and positional failures to parse_error. unknown_command_error
/// handles command selection failures.

export module etcli:parse_errors;

import :names;
import :declaration;
import :input;
import :parser;
import :option_grammar;
import :positional_grammar;
import std;

// ---------------------------------------------------------------------------
// Canonical parse-error model
//
// This partition is the fifth Milestone-2 (allocation-free parser core) stage
// (roadmap slug `parse-errors`). The three grammar stages that precede it each
// emit their own narrow, stage-local failure signal: command selection reports a
// @ref etcli::selection_stop, option parsing a @ref etcli::option_error, and
// positional assignment a @ref etcli::positional_error. This partition unifies
// those into ONE canonical value — @ref etcli::parse_error — carrying a stable
// category plus enough token and declaration context for a later stage to *name*
// the failure. It is deliberately the error MODEL, not its rendering: turning a
// @ref etcli::parse_error into human prose is Milestone-5 work (roadmap slug
// `diagnostic-render`), and this partition formats nothing.
//
// The taxonomy follows the tech-spec "Error model": a small value with a stable
// category, the offending token index and borrowed token view when applicable,
// the matched command identifier, and the related option or positional
// declaration identifier. The category set here covers exactly the Milestone-2
// grammar surface — unknown command, unknown long/short option, missing/unexpected
// option value, missing-required/too-many positionals, and bounded-state capacity
// exhaustion. The tech-spec error model also names categories produced by later
// milestones (invalid value, validation failed, counter overflow, duplicate
// option, ambiguous token); those are deferred to the stages that produce them
// and will *extend* @ref etcli::parse_error_category.
//
// Two categories are *postconditions* rather than stage failures:
// `missing_required_option` and `constraint_violated`. Neither can be decided
// while tokens are being consumed — "this option never appeared" and "this
// group was not satisfied" are only knowable once the whole stream is gone —
// so they are checked after the positional stage rather than mapped from a
// stage adapter. They carry no offending token for the same reason.
// Because the stage adapters switch over the enum with no silently-swallowing
// `default`, adding a category is a compile-time-checked change: every adapter
// that must handle it fails to compile until it does.
//
// Two accepted invariants are load-bearing:
//
//   * ADR 0002 (stack-only runtime): a @ref etcli::parse_error is a fixed-size
//     aggregate — a category enum, a handful of `std::size_t` indices, a `char`,
//     and a borrowed `std::string_view` that aliases the caller's argv storage.
//     It owns no runtime string and allocates nothing; building one from any
//     stage signal is a pure value computation. Capacity exhaustion is mapped to
//     the @ref etcli::parse_error_category::capacity_exceeded category, never a
//     growth (tech-spec invariant 5).
//   * Tech-spec invariant 7 (parse failures are values): every adapter returns a
//     @ref etcli::parse_error by value and throws nothing. A parse either yields
//     results or a @ref etcli::parse_error; there is no error-signalling throw.
//
// Declaration context. Each category carries the indices a formatter needs and no
// more. Command errors carry the command being selected; option errors carry the
// searched command for an unknown spelling and the *declaring* command/option
// (an inherited ancestor included) for a matched-option failure; positional
// errors carry the selected command and the related slot. Every index is an index
// into the compile-time tree (or @ref etcli::npos when none applies), never an
// owning name, so the formatter recovers the exact declaration from the frozen
// tree without this value retaining any tree storage.
//
// Seam for `bounded-parse-state` (roadmap slug, task 4918): the single fixed-
// capacity parse-state result holds one @ref etcli::parse_error (the first
// failure encountered along selection -> options -> positionals). That stage maps
// the option and positional signals with @ref etcli::to_parse_error and, when it
// classifies a residual token as an unrecognized command (a required subcommand or
// a precedence decision), builds the command error with @ref
// etcli::unknown_command_error; it stores the first non-`none` result. This
// partition supplies the value type and the mappings, not the orchestration —
// which is why the selection mapping is a named builder rather than a
// `to_parse_error` overload (see @ref etcli::unknown_command_error).
// ---------------------------------------------------------------------------

namespace etcli {

/**
 * @brief The stable category of a unified parse failure.
 *
 * The closed set of Milestone-2 grammar failures. `none` means no failure. The
 * remaining members each correspond to exactly one malformed-input shape a
 * grammar stage detects; a later milestone extends this enum with its own
 * categories (see the partition overview). Stage adapters switch over this enum
 * exhaustively with no `default`, so an added category is caught at compile time.
 */
export enum class parse_error_category {
  none,                        ///< No parse failure occurred.
  unknown_command,             ///< A token in command position named no subcommand.
  unknown_long_option,         ///< A `--name` token matched no declared option.
  unknown_short_option,        ///< A `-s` cluster character matched no declared option.
  missing_option_value,        ///< A value-taking option was supplied no value.
  unexpected_option_value,     ///< A flag option was given an attached `=value`.
  unknown_choice,              ///< A choice option's or positional's value is not one of its candidates.
  rejected_value,              ///< A validator rejected an option's or positional's value.
  missing_required_positional, ///< A required positional slot received no value.
  too_many_positionals,        ///< More tokens remained than the positionals accept.
  capacity_exceeded,           ///< A bounded occurrence store overflowed its capacity.
  missing_required_option,     ///< A required option was never supplied.
  constraint_violated          ///< A declared constraint group was not satisfied.
};

/**
 * @brief A single, canonical parse failure with token and declaration context.
 *
 * The unified value the three grammar stages map into. It records the stable
 * @ref category_, the offending argv token index and borrowed token view (empty
 * when the failure has no token, such as a value missing at end of input), the
 * matched or searched command index, the related option and positional slot
 * indices, and the offending short-option character. Every declaration reference
 * is an index into the compile-time tree, or `npos` when that context does not
 * apply to the category; the value owns no runtime storage beyond a borrowed
 * @ref token_ that aliases caller argv storage (tech-spec invariant 4) and is
 * therefore valid only for that storage's lifetime. It performs no dynamic
 * allocation, and constructing one throws nothing. Data members precede the
 * accessors per the project layout convention.
 */
export struct parse_error {
  /** @brief The failure category; `parse_error_category::none` when no failure occurred. */
  parse_error_category category_{parse_error_category::none};
  /** @brief The argv token index of the offending or missing token. */
  std::size_t token_index_{};
  /** @brief The offending token, borrowed from caller storage; empty when none applies. */
  std::string_view token_{};
  /** @brief Pre-order index of the command the failure concerns, or `npos`. */
  std::size_t command_index_{npos};
  /** @brief Index of the related option within its declaring command, or `npos`. */
  std::size_t option_index_{npos};
  /** @brief Index of the related positional within the command, or `npos`. */
  std::size_t positional_index_{npos};
  /** @brief The offending short-option character, or `no_short_name` when not applicable. */
  char short_name_{no_short_name};
  /**
   * @brief Index of the related constraint group within its declaring command, or `npos`.
   *
   * Set only for `parse_error_category::constraint_violated`. A group is
   * identified by index rather than by name because a group's name is optional
   * (@ref etcli::constraint_node::name_), so the index is the only identifier
   * every group has.
   */
  std::size_t constraint_index_{npos};
  /**
   * @brief Index of the candidate nearest to the offending value, or `npos`.
   *
   * Set only for `parse_error_category::unknown_choice`, and then only when a
   * candidate lies within edit distance 2 of the value. It indexes the candidates
   * of the option or positional the error names, so a renderer reads the text
   * from the declaration and the error holds no string.
   */
  std::size_t suggestion_index_{npos};
  /**
   * @brief The nearest declared spelling of an unknown command or long option.
   *
   * Set for `parse_error_category::unknown_command` and
   * `parse_error_category::unknown_long_option`, and then only when a visible
   * spelling lies within edit distance 2 of the offending text (SPEC-ERR-3). A
   * view into the declaration tree, which outlives the parse. An unknown short
   * option keeps its suggestion in @ref suggestion_short_ instead; read either
   * through @ref suggestion().
   */
  std::string_view suggestion_{};
  /**
   * @brief The `-x` form nearest an unknown short option, as `{'-', x}`, or zeros.
   *
   * A short form is not stored as one string anywhere in the tree (a short name is
   * a single character), so the error carries the two characters itself.
   */
  std::array<char, 2> suggestion_short_{};
  /**
   * @brief What the validator said about a rejected value.
   *
   * Set only for `parse_error_category::rejected_value`: the message the
   * validator returned, a view that outlives the parse (SPEC-OPT-15).
   * `render_parse_error` writes it after the quoted token.
   */
  std::string_view message_{};
  /**
   * @brief Whether @ref token_ is the value of an environment variable, not a command-line token.
   *
   * Set by `etcli::with_environment` for a `set_true` option whose variable holds
   * something other than `true` or `false`: the error is
   * `parse_error_category::unexpected_option_value`, @ref token_ is the whole
   * value as the lookup returned it (never shortened), and @ref command_index_ and
   * @ref option_index_ name the option. `render_parse_error` then quotes
   * `'--name=<value>'`, the line the same value typed would give.
   */
  bool environment_{false};

  /**
   * @brief Whether the offending token is an environment variable's value.
   * @return True when @ref environment_ is set.
   */
  [[nodiscard]] constexpr auto from_environment() const -> bool {
    return environment_;
  }

  /**
   * @brief The failure category.
   * @return The category, or `parse_error_category::none`.
   */
  [[nodiscard]] constexpr auto category() const -> parse_error_category {
    return category_;
  }

  /**
   * @brief The argv token index of the offending or missing token.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The offending token view.
   * @return The borrowed token that triggered the failure; empty when none applies.
   */
  [[nodiscard]] constexpr auto token() const -> std::string_view {
    return token_;
  }

  /**
   * @brief The command the failure concerns.
   * @return The pre-order command index, or `npos` when no command context applies.
   */
  [[nodiscard]] constexpr auto command_index() const -> std::size_t {
    return command_index_;
  }

  /**
   * @brief The related option within its declaring command.
   * @return The option index, or `npos` when no option context applies.
   */
  [[nodiscard]] constexpr auto option_index() const -> std::size_t {
    return option_index_;
  }

  /**
   * @brief The related positional slot within the command.
   * @return The positional index, or `npos` when no positional context applies.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
  }

  /**
   * @brief The offending short-option character.
   * @return The character for a short-option failure, or `no_short_name`.
   */
  [[nodiscard]] constexpr auto short_name() const -> char {
    return short_name_;
  }

  /**
   * @brief The related constraint group within its declaring command.
   * @return The group index, or `npos` when no constraint context applies.
   */
  [[nodiscard]] constexpr auto constraint_index() const -> std::size_t {
    return constraint_index_;
  }

  /**
   * @brief The nearest candidate of an unknown choice value.
   * @return The candidate index, or `npos` when none applies or none is close.
   */
  [[nodiscard]] constexpr auto suggestion_index() const -> std::size_t {
    return suggestion_index_;
  }

  /**
   * @brief The suggested spelling for an unknown command, long option or short option.
   *
   * For an unknown command or long option it is a view into the declaration tree;
   * for an unknown short option it is a view of this error's own two characters
   * (`-x`), so it is valid while this value is alive and not copied from. An
   * unknown choice value has no spelling here: it names a candidate by
   * @ref suggestion_index().
   *
   * @return The suggested spelling, or an empty view when none applies.
   */
  [[nodiscard]] constexpr auto suggestion() const -> std::string_view {
    if (suggestion_short_[1] != no_short_name) {
      return std::string_view{suggestion_short_.data(), suggestion_short_.size()};
    }
    return suggestion_;
  }

  /**
   * @brief The validator's message for a rejected value.
   * @return The message, or an empty view when the failure is not a
   *         `parse_error_category::rejected_value`.
   */
  [[nodiscard]] constexpr auto message() const -> std::string_view {
    return message_;
  }

  /**
   * @brief Whether this value records a failure.
   * @return True when @ref category_ is not `parse_error_category::none`.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return category_ != parse_error_category::none;
  }

  /**
   * @brief Compare two parse errors by their contents.
   * @return True when category, token index, token, command, option, positional,
   *         short-name, constraint context and suggestions all match.
   */
  constexpr auto operator==(parse_error const&) const -> bool = default;
};

/**
 * @brief Build the canonical unknown-command error for a selection's residual token.
 *
 * Unlike the option and positional adapters, command selection does not
 * independently produce an error: a `selection_stop` is a *normal* outcome
 * (the parser partition states both reasons are non-errors), because a residual
 * non-command token is very often a legitimate option or positional the next
 * stage consumes. Deciding that a residual token is instead an unrecognized
 * command — because a subcommand is required, or because grammar precedence
 * (Milestone-4, roadmap slug `grammar-precedence`) assigns the token to command
 * position and no later stage claims it — is the caller's classification, not
 * something the stop reason determines alone. This function is therefore a named
 * builder the caller invokes once it has made that decision, rather than a
 * `to_parse_error` overload that would wrongly flag every residual option token.
 *
 * When selection consumed every token there is no residual to misclassify, so the
 * result is a `parse_error_category::none` value; otherwise it is a
 * `parse_error_category::unknown_command` naming the residual token (read from
 * @p cursor, which selection left positioned at it), its index, and the command
 * whose children were searched, and the suggestion the selection found for it
 * (`command_selection::suggestion`), as `parse` gives one. Formats nothing;
 * throws nothing.
 *
 * @tparam Capacity Character capacity of the selection's stored path segments.
 * @tparam MaxDepth Maximum representable path depth of the selection.
 * @param selection The command-selection outcome whose residual token is classified.
 * @param cursor The cursor as selection left it, positioned at the residual token
 *        for `selection_stop::non_command_token`.
 * @return The unknown-command error, or a `parse_error_category::none` value
 *         when selection was exhausted. Performs no dynamic allocation.
 */
export template <std::size_t Capacity, std::size_t MaxDepth>
[[nodiscard]] constexpr auto unknown_command_error(command_selection<Capacity, MaxDepth> const& selection,
                                                   argument_cursor const&                       cursor) -> parse_error {
  switch (selection.stop()) {
  case selection_stop::exhausted:
    return {};
  case selection_stop::non_command_token:
    return parse_error{.category_      = parse_error_category::unknown_command,
                       .token_index_   = cursor.index(),
                       .token_         = cursor.exhausted() ? std::string_view{} : cursor.peek(),
                       .command_index_ = selection.index(),
                       .suggestion_    = selection.suggestion()};
  }
  std::unreachable();
}

/**
 * @brief Map an option-grammar signal to a canonical `parse_error`.
 *
 * Translates each `option_error_kind` into its `parse_error_category` and
 * carries the token context the signal already holds. An unknown long or short
 * option has no owning declaration, so it records @p command_index (the command
 * whose option set, together with its ancestors', was searched) with an `npos`
 * option; a matched-option failure (missing or unexpected value) records the
 * declaring command and option the signal captured, which may be an inherited
 * ancestor; a capacity overflow concerns the occurrence container rather than one
 * option, so it records @p command_index with an `npos` option. The switch is
 * exhaustive with no `default`, so a new `option_error_kind` fails to compile
 * here until it is handled. Formats nothing; throws nothing.
 *
 * @param error The option-grammar signal (a `option_error_kind::none` value
 *        maps to a `parse_error_category::none` result).
 * @param command_index Pre-order index of the selected command whose options were
 *        parsed (from `command_selection::index`).
 * @return The canonical error. Performs no dynamic allocation.
 */
export [[nodiscard]] constexpr auto to_parse_error(option_error const& error, std::size_t command_index) -> parse_error {
  switch (error.kind_) {
  case option_error_kind::none:
    return {};
  case option_error_kind::unknown_long_option:
    return parse_error{.category_      = parse_error_category::unknown_long_option,
                       .token_index_   = error.token_index_,
                       .token_         = error.token_,
                       .command_index_ = command_index,
                       .suggestion_    = error.suggestion_};
  case option_error_kind::unknown_short_option:
    return parse_error{.category_         = parse_error_category::unknown_short_option,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .short_name_       = error.short_name_,
                       .suggestion_short_ = error.suggestion_short_ == no_short_name
                                                ? std::array<char, 2>{}
                                                : std::array<char, 2>{'-', error.suggestion_short_}};
  case option_error_kind::missing_value:
    return parse_error{.category_      = parse_error_category::missing_option_value,
                       .token_index_   = error.token_index_,
                       .token_         = error.token_,
                       .command_index_ = error.command_index_,
                       .option_index_  = error.option_index_,
                       .short_name_    = error.short_name_};
  case option_error_kind::unexpected_value:
    return parse_error{.category_      = parse_error_category::unexpected_option_value,
                       .token_index_   = error.token_index_,
                       .token_         = error.token_,
                       .command_index_ = error.command_index_,
                       .option_index_  = error.option_index_,
                       .short_name_    = error.short_name_};
  case option_error_kind::unknown_choice:
    return parse_error{.category_         = parse_error_category::unknown_choice,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = error.command_index_,
                       .option_index_     = error.option_index_,
                       .short_name_       = error.short_name_,
                       .suggestion_index_ = error.suggestion_index_};
  case option_error_kind::rejected_value:
    return parse_error{.category_      = parse_error_category::rejected_value,
                       .token_index_   = error.token_index_,
                       .token_         = error.token_,
                       .command_index_ = error.command_index_,
                       .option_index_  = error.option_index_,
                       .short_name_    = error.short_name_,
                       .message_       = error.message_};
  case option_error_kind::capacity_exceeded:
    return parse_error{.category_      = parse_error_category::capacity_exceeded,
                       .token_index_   = error.token_index_,
                       .token_         = error.token_,
                       .command_index_ = command_index};
  }
  std::unreachable();
}

/**
 * @brief Map a positional-grammar signal to a canonical `parse_error`.
 *
 * Translates each `positional_error_kind` into its `parse_error_category`,
 * carrying the token context the signal holds and recording @p command_index as
 * the command whose positionals were assigned. A missing-required or capacity
 * failure carries the related slot index the signal captured; a too-many failure
 * belongs to no slot and carries `npos`, matching the signal. The switch is
 * exhaustive with no `default`, so a new `positional_error_kind` fails to
 * compile here until it is handled. Formats nothing; throws nothing.
 *
 * @param error The positional-grammar signal (a `positional_error_kind::none`
 *        value maps to a `parse_error_category::none` result).
 * @param command_index Pre-order index of the selected command whose positionals
 *        were assigned (from `command_selection::index`).
 * @return The canonical error. Performs no dynamic allocation.
 */
export [[nodiscard]] constexpr auto to_parse_error(positional_error const& error, std::size_t command_index) -> parse_error {
  switch (error.kind_) {
  case positional_error_kind::none:
    return {};
  case positional_error_kind::missing_required:
    return parse_error{.category_         = parse_error_category::missing_required_positional,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .positional_index_ = error.positional_index_};
  case positional_error_kind::too_many:
    return parse_error{.category_         = parse_error_category::too_many_positionals,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .positional_index_ = error.positional_index_};
  case positional_error_kind::unknown_choice:
    return parse_error{.category_         = parse_error_category::unknown_choice,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .positional_index_ = error.positional_index_,
                       .suggestion_index_ = error.suggestion_index_};
  case positional_error_kind::rejected_value:
    return parse_error{.category_         = parse_error_category::rejected_value,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .positional_index_ = error.positional_index_,
                       .message_          = error.message_};
  case positional_error_kind::capacity_exceeded:
    return parse_error{.category_         = parse_error_category::capacity_exceeded,
                       .token_index_      = error.token_index_,
                       .token_            = error.token_,
                       .command_index_    = command_index,
                       .positional_index_ = error.positional_index_};
  }
  std::unreachable();
}

} // namespace etcli
