/// @file etcli-positional-grammar.cppm
/// @brief Assign plain argument tokens to positional declarations.
///
/// parse_positionals returns a positional_parse that carries the assigned occurrences and
/// any positional_error.

export module etcli:positional_grammar;

import :names;
import :declaration;
import :input;
import :conversion;
import std;

// ---------------------------------------------------------------------------
// Positional token grammar
//
// This partition is the fourth Milestone-2 (allocation-free parser core) stage.
// It runs after option parsing (`:option_grammar`, roadmap slug `option-grammar`)
// has consumed the selected command's option tokens and left the cursor at the
// first positional token — or, when a `--` terminator was seen, at the first token
// of the post-`--` passthrough tail. From there it assigns the remaining tokens to
// the selected command's declared positionals in declaration order, per
// product-spec "Positional arguments with required, optional, and bounded repeated
// forms" and tech-spec "Runtime parser / State machine" (the positional cursor).
//
// The stage is deliberately *grammar only*, mirroring the option stage. It emits a
// bounded sequence of structured occurrences — which declared positional slot a
// token filled, and the raw borrowed value view — and a first structured error for
// the later parse-error stage (roadmap slug `parse-errors`) to classify and
// format. It does not convert values to typed results, enforce constraints or
// validators, or render anything; those are done by later stages (`apply_positional` converts and assigns the
// values, `result_from` builds the typed result). Every stored
// value is a `std::string_view` aliasing the caller's argv storage.
//
// Two accepted invariants are load-bearing:
//
//   * ADR 0002 (stack-only runtime): assignment performs no dynamic allocation.
//     The occurrence sequence lives in a caller-templated, fixed-capacity
//     @ref etcli::positional_parse array; occurrence overflow is a structured
//     @ref etcli::positional_error_kind::capacity_exceeded error, never a growth
//     (tech-spec invariant 5). The walk keeps only a slot index and a per-slot
//     acceptance counter; there is no heap and no recursion.
//   * ADR 0005 (hybrid declaration): the tree is threaded as an `auto` non-type
//     template parameter, so @ref etcli::parse_positionals specializes on the
//     concrete tree value and reads the selected command's positionals directly
//     from the frozen pre-order table by index.
//
// Assignment rule (documented where the specs leave a conventional choice):
//
//   * Positionals are filled left-to-right. Each slot greedily accepts up to its
//     declared @ref etcli::positional_node::maximum_count_ tokens before the walk
//     advances to the next slot. Because the declaration validator
//     (`ordered_positionals`) guarantees required-before-optional order and at most
//     one variadic tail (a `maximum_count_ > 1` slot, which must be last), this
//     single greedy left-to-right pass is unambiguous: every leading slot has
//     capacity one and consumes exactly one token, and only the final slot may
//     absorb several. No backtracking is needed or performed.
//   * A slot that is @ref etcli::positional_node::required_ but receives no token
//     (the input ran out) is a structured
//     @ref etcli::positional_error_kind::missing_required error carrying the slot
//     index and the cursor position where the missing value would have appeared.
//     An optional slot that receives no token is silently absent — no occurrence,
//     no error.
//   * Tokens left over after the last declared slot is filled (including a command
//     with no positionals at all) are a structured
//     @ref etcli::positional_error_kind::too_many error carrying the position and
//     borrowed view of the first extra token — the "unexpected positional" category
//     the tech-spec error model names.
//   * Only the *first* structured error is retained; a missing-required slot
//     implies the input was already exhausted, so it cannot coexist with a
//     too-many tail, and a capacity overflow stops the walk immediately.
//
// Everything the cursor still holds on entry is positional: a token that looks like
// an option (`--force`) but appears after the option stage stopped — most plainly
// in the post-`--` passthrough tail — is assigned as an ordinary positional value.
// This stage neither re-recognizes options nor consults the `--` terminator (the
// option stage already consumed it); it simply drains the cursor into slots.
//
// Scope handed to later stages: the occurrence sequence and the first structured
// error are the seam the parse-error and typed-conversion stages consume; the
// positionals themselves are always *local* to the selected command (unlike
// options, positionals are not inherited from ancestors).
// ---------------------------------------------------------------------------

namespace etcli {

/**
 * @brief The default maximum number of positional occurrences one parse records.
 *
 * Dimensions the fixed-capacity occurrence array of `positional_parse` when no
 * explicit bound is supplied. Overriding it selects a different bounded capacity;
 * exceeding the active bound is a structured
 * `positional_error_kind::capacity_exceeded` error, never a growth.
 */
export inline constexpr std::size_t default_max_positional_occurrences = 32;

/**
 * @brief The classification of a positional-grammar failure.
 *
 * This stage records the *first* failure as a structured value for the later
 * parse-error stage (roadmap slug `parse-errors`) to map onto a diagnostic
 * category and format; this stage renders no prose. `none` means the assignment
 * carried no error.
 */
export enum class positional_error_kind {
  none,             ///< No positional-grammar error occurred.
  missing_required, ///< A required positional slot received no value.
  too_many,         ///< More tokens remained than the declared positionals accept.
  unknown_choice,   ///< A choice positional's value is not one of its candidates.
  rejected_value,   ///< The positional's validator rejected a value.
  capacity_exceeded ///< More occurrences appeared than the bound can hold.
};

/**
 * @brief A single structurally assigned positional occurrence.
 *
 * Records which declared positional slot (by its index within the selected
 * command's local positional array) a token filled and the raw, borrowed value
 * view. A variadic tail slot may appear in several consecutive occurrences, one
 * per token it absorbed. The value is a borrowed view into the caller's argv
 * storage (tech-spec invariant 4); it is valid only for that storage's lifetime.
 * Typed conversion is not done here: `apply_positional` converts the value and
 * `result_from` builds the typed result. Data members precede the
 * accessors per the project layout convention.
 */
export struct positional_occurrence {
  /** @brief Index of the filled positional within the command's local positionals, or `npos`. */
  std::size_t positional_index_{npos};
  /** @brief Zero-based argv token index at which the value appeared. */
  std::size_t token_index_{};
  /** @brief The raw, borrowed value view aliasing caller argv storage. */
  std::string_view value_{};

  /**
   * @brief The filled positional's index within the command's local positionals.
   * @return The positional index, or `npos` when unset.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
  }

  /**
   * @brief The argv token index where the value appeared.
   * @return The zero-based token index.
   */
  [[nodiscard]] constexpr auto token_index() const -> std::size_t {
    return token_index_;
  }

  /**
   * @brief The raw, borrowed value view.
   * @return The assigned value.
   */
  [[nodiscard]] constexpr auto value() const -> std::string_view {
    return value_;
  }

  /**
   * @brief Compare two occurrences by their contents.
   * @return True when positional index, token index, and value all match.
   */
  constexpr auto operator==(positional_occurrence const&) const -> bool = default;
};

/**
 * @brief The first structured positional-grammar error, or
 *        `positional_error_kind::none`.
 *
 * A minimal value carrying only what the later parse-error stage needs to classify
 * and format: the failure kind, the related positional slot index (`npos` for a
 * too-many tail that belongs to no slot), the offending or missing argv token
 * index, and the borrowed offending token view (empty for a missing value). Data
 * members precede the accessors.
 */
export struct positional_error {
  /** @brief The failure classification; `positional_error_kind::none` when no error occurred. */
  positional_error_kind kind_{positional_error_kind::none};
  /** @brief The related positional slot index, or `npos` when none applies. */
  std::size_t positional_index_{npos};
  /** @brief The argv token index of the offending or missing token. */
  std::size_t token_index_{};
  /** @brief The offending token, borrowed from caller storage; empty for a missing value. */
  std::string_view token_{};
  /**
   * @brief Index of the candidate nearest to the offending value, or `npos`.
   *
   * Set only for `positional_error_kind::unknown_choice`, and then only when a
   * candidate lies within edit distance 2 of the value. It indexes the candidates
   * of the positional @ref positional_index_ names.
   */
  std::size_t suggestion_index_{npos};
  /**
   * @brief What the validator said about a rejected value, or empty.
   *
   * Set only for `positional_error_kind::rejected_value`: the message the
   * validator returned, which outlives the parse (SPEC-OPT-15).
   */
  std::string_view message_{};

  /**
   * @brief The error classification.
   * @return The failure kind, or `positional_error_kind::none`.
   */
  [[nodiscard]] constexpr auto kind() const -> positional_error_kind {
    return kind_;
  }

  /**
   * @brief The related positional slot index.
   * @return The slot index, or `npos` when the error belongs to no slot.
   */
  [[nodiscard]] constexpr auto positional_index() const -> std::size_t {
    return positional_index_;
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
   * @return The borrowed token that triggered the error; empty for a missing value.
   */
  [[nodiscard]] constexpr auto token() const -> std::string_view {
    return token_;
  }

  /**
   * @brief Whether this value records a failure.
   * @return True when @ref kind_ is not `positional_error_kind::none`.
   */
  [[nodiscard]] constexpr auto failed() const -> bool {
    return kind_ != positional_error_kind::none;
  }

  /**
   * @brief Compare two error signals by their contents.
   * @return True when kind, positional index, token index, token, and suggestion all match.
   */
  constexpr auto operator==(positional_error const&) const -> bool = default;
};

/**
 * @brief The outcome of assigning a command's positional tokens.
 *
 * A value type owning a fixed-capacity sequence of @ref positional_occurrence plus
 * a logical count and the first structured @ref positional_error. It performs no
 * dynamic allocation and borrows no storage of its own beyond the value views
 * inside its occurrences (which alias caller argv storage). Data members precede
 * the accessors.
 *
 * @tparam MaxOccurrences Fixed capacity of the occurrence sequence.
 */
export template <std::size_t MaxOccurrences = default_max_positional_occurrences>
struct positional_parse {
  /** @brief Occurrence storage; only the first @ref count_ entries are valid. */
  std::array<positional_occurrence, MaxOccurrences> occurrences_{};
  /** @brief Number of valid occurrences. */
  std::size_t count_{};
  /** @brief The first structured error, or a `positional_error_kind::none` value. */
  positional_error error_{};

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
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> positional_occurrence const& {
    return occurrences_.at(index);
  }

  /**
   * @brief A borrowed view over the recorded occurrences.
   * @return A span covering the first @ref count_ occurrences.
   */
  [[nodiscard]] constexpr auto occurrences() const -> std::span<positional_occurrence const> {
    return std::span<positional_occurrence const>{occurrences_.data(), count_};
  }

  /**
   * @brief Whether a positional-grammar error was recorded.
   * @return True when @ref error_ records a failure.
   */
  [[nodiscard]] constexpr auto has_error() const -> bool {
    return error_.failed();
  }

  /**
   * @brief The first structured grammar error.
   * @return The error signal; `positional_error_kind::none` when assignment succeeded.
   */
  [[nodiscard]] constexpr auto error() const -> positional_error const& {
    return error_;
  }

  /**
   * @brief Compare two parses by their contents.
   * @return True when occurrences, count, and error all match.
   */
  constexpr auto operator==(positional_parse const&) const -> bool = default;
};

namespace detail {

// The plain tokens `parse` collects while it reads options: every token that is
// neither an option, an option's value nor a command word, in argv order. The
// selected command is known only once the whole stream has been read, so the
// tokens wait here and are assigned to its positional slots afterwards. The
// store is as large as the positional occurrence store; a token past it is
// remembered (first one only) and reported as `capacity_exceeded` unless an
// earlier positional error comes first.
template <std::size_t Capacity>
struct pending_positionals {
  std::array<positional_occurrence, Capacity> tokens_{};
  std::size_t                                 count_{};
  bool                                        overflowed_{false};
  std::size_t                                 overflow_index_{};
  std::string_view                            overflow_token_{};
  std::size_t                                 terminator_index_{npos};

  constexpr auto store(std::size_t token_index, std::string_view token) -> void {
    if (count_ < Capacity) {
      tokens_[count_] = positional_occurrence{.positional_index_ = npos, .token_index_ = token_index, .value_ = token};
      ++count_;
    } else if (!overflowed_) {
      overflowed_     = true;
      overflow_index_ = token_index;
      overflow_token_ = token;
    }
  }

  constexpr auto terminated_at(std::size_t token_index) -> void {
    terminator_index_ = token_index;
  }

  // Whether the token at @p position was written before any `--`.
  [[nodiscard]] constexpr auto before_terminator(std::size_t position) const -> bool {
    return terminator_index_ == npos || tokens_[position].token_index_ < terminator_index_;
  }
};

// A read-only walk over the pending tokens with the interface of a cursor, so
// the one assignment routine serves both the staged `parse_positionals` (over an
// `argument_cursor`) and `parse` (over this).
template <std::size_t Capacity>
class pending_source {
  pending_positionals<Capacity> const* _pending;
  std::size_t                          _next{0};
  std::size_t                          _end_index;

public:
  constexpr pending_source(pending_positionals<Capacity> const& pending, std::size_t end_index)
      : _pending{&pending}, _end_index{end_index} {
  }

  [[nodiscard]] constexpr auto exhausted() const -> bool {
    return _next >= _pending->count_;
  }

  // The argv index of the next token; past the last token, where the stream ended.
  [[nodiscard]] constexpr auto index() const -> std::size_t {
    return exhausted() ? _end_index : _pending->tokens_[_next].token_index_;
  }

  [[nodiscard]] constexpr auto peek() const -> std::string_view {
    return _pending->tokens_[_next].value_;
  }

  constexpr auto advance() -> std::string_view {
    return _pending->tokens_[_next++].value_;
  }
};

// Assign the tokens a source yields to the command's positional slots, left to
// right, each slot taking up to its `maximum_count_` before the next begins. The
// first error is kept; a choice positional's value that is not a candidate is an
// error but the walk goes on, so the occurrences it did assign are recorded.
template <auto Tree, std::size_t MaxOccurrences, typename Source>
constexpr auto assign_positionals(std::size_t command_index, Source& source) -> positional_parse<MaxOccurrences> {
  positional_parse<MaxOccurrences> result{};

  if (command_index >= Tree.size()) {
    return result;
  }
  auto const& command = Tree.nodes_[command_index];

  // Record one occurrence, or flag capacity exhaustion. Returns false when the
  // bound is full so the caller stops the walk.
  auto push = [&result](std::size_t positional_index, std::size_t token_index, std::string_view value) -> bool {
    if (result.count_ >= MaxOccurrences) {
      if (!result.has_error()) {
        result.error_ = positional_error{.kind_             = positional_error_kind::capacity_exceeded,
                                         .positional_index_ = positional_index,
                                         .token_index_      = token_index,
                                         .token_            = value};
      }
      return false;
    }
    result.occurrences_[result.count_] =
        positional_occurrence{.positional_index_ = positional_index, .token_index_ = token_index, .value_ = value};
    ++result.count_;
    return true;
  };

  for (std::size_t slot = 0; slot < command.positional_count_; ++slot) {
    auto const& positional = command.positionals_[slot];
    std::size_t accepted   = 0;
    while (accepted < positional.maximum_count_ && !source.exhausted()) {
      std::size_t const      token_index = source.index();
      std::string_view const value       = source.advance();
      if (!push(slot, token_index, value)) {
        return result;
      }
      if (positional.value_ == value_kind::choice && !result.has_error()) {
        auto const checked = check_choice(value, positional.completion_);
        if (!checked.member_) {
          result.error_ = positional_error{.kind_             = positional_error_kind::unknown_choice,
                                           .positional_index_ = slot,
                                           .token_index_      = token_index,
                                           .token_            = value,
                                           .suggestion_index_ = checked.suggestion_};
        }
      }
      // The validator sees each token after the choice check, which has not
      // failed when this runs (SPEC-PARSE-26); the first error is the one kept.
      if (positional.validator_ != nullptr && !result.has_error()) {
        if (auto const rejection = positional.validator_(value); rejection.has_value()) {
          result.error_ = positional_error{.kind_             = positional_error_kind::rejected_value,
                                           .positional_index_ = slot,
                                           .token_index_      = token_index,
                                           .token_            = value,
                                           .message_          = *rejection};
        }
      }
      ++accepted;
    }
    if (accepted == 0 && positional.required_ && !result.has_error()) {
      result.error_ = positional_error{.kind_             = positional_error_kind::missing_required,
                                       .positional_index_ = slot,
                                       .token_index_      = source.index(),
                                       .token_            = std::string_view{}};
    }
  }

  if (!source.exhausted() && !result.has_error()) {
    result.error_ = positional_error{.kind_             = positional_error_kind::too_many,
                                     .positional_index_ = npos,
                                     .token_index_      = source.index(),
                                     .token_            = source.peek()};
  }

  return result;
}

} // namespace detail

/**
 * @brief Assign a selected command's positional tokens to its declared slots.
 *
 * Beginning at the cursor's current token (which the option stage left at the
 * first positional or the post-`--` tail), drains every remaining token into the
 * command at @p command_index within @p Tree, filling its declared positionals
 * left-to-right. Each slot greedily accepts up to its
 * `positional_node::maximum_count_` tokens; because the declaration validator
 * orders positionals required-before-optional with at most one trailing variadic,
 * this single pass is unambiguous. Every assignment is recorded as a
 * `positional_occurrence` naming the filled slot and its raw borrowed value.
 *
 * This is the staged assignment; `parse` runs the same routine over the plain
 * tokens it collected from the whole stream, so the two assign alike and differ
 * only in where the tokens come from.
 *
 * A required slot left without a token is a structured
 * `positional_error_kind::missing_required` error; tokens remaining after the
 * last slot is filled are a `positional_error_kind::too_many` error; a value of
 * a `choice` positional that is not a candidate is a
 * `positional_error_kind::unknown_choice` error (with the nearest candidate as
 * a suggestion); a value its validator rejects is a
 * `positional_error_kind::rejected_value` error; and exceeding @p MaxOccurrences is a
 * `positional_error_kind::capacity_exceeded` error. Only the first error is
 * retained. This function matches no options, consults no `--` terminator
 * (already consumed upstream), formats nothing, and throws nothing.
 *
 * @tparam Tree The declaration tree value threaded as a non-type template
 *         parameter (ADR 0005); the positional set of one of its nodes is filled.
 * @tparam MaxOccurrences Fixed capacity of the recorded occurrence sequence.
 * @param command_index Pre-order index of the selected command whose local
 *        positionals apply (from `command_selection::index`).
 * @param cursor The token cursor; consumed to exhaustion (or until an error or
 *        capacity stops it) and left positioned there.
 * @return The recorded occurrences and first structured error. Performs no dynamic
 *         allocation.
 */
export template <auto Tree, std::size_t MaxOccurrences = default_max_positional_occurrences>
[[nodiscard]] constexpr auto parse_positionals(std::size_t command_index, argument_cursor& cursor)
    -> positional_parse<MaxOccurrences> {
  return detail::assign_positionals<Tree, MaxOccurrences>(command_index, cursor);
}

} // namespace etcli
