/// @file etcli-input.cppm
/// @brief Read argument text without taking ownership of its storage.
///
/// borrowed_arguments and argument_cursor borrow the caller's text. Use at or try_advance
/// to detect missing tokens.

export module etcli:input;

import std;

// ---------------------------------------------------------------------------
// Borrowed parser input
//
// This partition is the first Milestone-2 (allocation-free parser core) layer:
// the zero-copy, non-owning input the whole runtime parser reads from. Every
// later parser stage (command selection, option grammar, positionals, error
// reporting, and bounded parse state) consumes tokens through the types here.
//
// The design follows the tech-spec "Runtime parser / Input contract": the
// parser accepts borrowed arguments either as `int`/`char**` through a thin
// adapter or as a span of `std::string_view`, it does not tokenize a shell
// command line, and it does not copy argument text. Two accepted invariants are
// load-bearing here:
//
//   * ADR 0002 (stack-only runtime): the input layer performs no dynamic
//     allocation. It is borrowed views plus a bounded cursor; its only capacity
//     is the caller-owned `argv` storage, which it never owns.
//   * Tech-spec invariant 4 and 10 (borrowed text / no retained references):
//     every token is a `std::string_view` aliasing caller-owned storage, and
//     the parse result "must not outlive the input text". The lifetime contract
//     is therefore a *hard* property of these types and is documented on each of
//     them; misuse is the exact class of bug (dangling `argv` views) called out
//     as a known hazard.
//
// argv[0] handling: the tech-spec and product-spec are silent on whether the
// program-name element is a parser token, so this layer takes the conventional
// POSIX view. @ref etcli::borrowed_arguments::from_process treats `argv[0]`
// as the program name, exposes it separately through
// @ref etcli::borrowed_arguments::program_name, and presents only `argv[1]`
// onward as the argument tokens the cursor walks. Callers that have already
// stripped the program name use the `std::string_view` span factories, which
// treat every element as an argument token.
// ---------------------------------------------------------------------------

namespace etcli {

/**
 * @brief A non-owning, zero-copy view over a program's argument tokens.
 *
 * A `borrowed_arguments` value stores only pointers and a count; it never owns
 * or copies argument text. Each token is produced on access as a
 * `std::string_view` that aliases the caller-owned storage the view was built
 * from — either the C strings of an `argc`/`argv` pair or the elements of a
 * caller-supplied `std::string_view` span.
 *
 * @par Lifetime contract
 * The returned token views, this object, and any @ref argument_cursor or
 * sub-view derived from it are valid **only while the underlying caller storage
 * lives**. For an `argc`/`argv` source that is the process argument block; for a
 * span source it is the memory the span refers to (including the character
 * buffers the element views themselves point at). Retaining a token view, a
 * cursor, or a parse result beyond that storage's lifetime is undefined
 * behavior. This type is deliberately a borrowed view and never a copy of the
 * strings, so the contract is enforced by construction: there is no owning
 * storage into which text could be smuggled.
 *
 * @par Allocation
 * Construction, token access, sub-viewing, and cursor creation perform no
 * dynamic allocation.
 */
export class borrowed_arguments {
  /** @brief The program-name element, or empty when the source supplied none. */
  std::string_view _program_name{};
  /** @brief C-string backing (from `argc`/`argv`), or null when span-backed. */
  char const* const* _c_tokens{nullptr};
  /** @brief `string_view` backing (from a span), or null when C-string-backed. */
  std::string_view const* _sv_tokens{nullptr};
  /** @brief Number of argument tokens, excluding the program name. */
  std::size_t _count{0};

  /**
   * @brief Construct a C-string-backed view (used by @ref from_process).
   * @param program_name The program-name element, or empty for none.
   * @param c_tokens Pointer to the first argument token, or null for none.
   * @param count Number of argument tokens starting at @p c_tokens.
   */
  constexpr borrowed_arguments(std::string_view program_name, char const* const* c_tokens, std::size_t count)
      : _program_name{program_name}, _c_tokens{c_tokens}, _count{count} {
  }

public:
  /** @brief Construct an empty view: no program name and no tokens. */
  constexpr borrowed_arguments() = default;

  /**
   * @brief Adapt a raw `argc`/`argv` pair, treating `argv[0]` as the program
   *        name.
   *
   * The element at `argv[0]` becomes the @ref program_name and is not a parser
   * token; `argv[1]` through `argv[argc - 1]` become the argument tokens. A
   * non-positive @p argc or a null @p argv yields an empty view. The resulting
   * view borrows the `argv` character storage directly; see the class lifetime
   * contract.
   *
   * @param argc Standard argument count.
   * @param argv Standard argument vector; caller-owned for the view's lifetime.
   * @return A view over `argv[1..argc)` with `argv[0]` as the program name.
   */
  [[nodiscard]] static constexpr auto from_process(int argc, char const* const* argv) -> borrowed_arguments {
    if (argc <= 0 || argv == nullptr) {
      return {};
    }
    std::string_view const   program = argv[0] != nullptr ? std::string_view{argv[0]} : std::string_view{};
    auto const               count   = static_cast<std::size_t>(argc) - 1U;
    char const* const* const tokens  = count == 0U ? nullptr : argv + 1;
    return borrowed_arguments{program, tokens, count};
  }

  /**
   * @brief Adapt a span of already-tokenized argument views.
   *
   * Every element of @p tokens is treated as an argument token; no element is
   * interpreted as a program name. Use @ref from_process, or the
   * program-name overload, when the first element is the program name. The
   * resulting view borrows both the span and the character buffers its elements
   * point at; see the class lifetime contract.
   *
   * @param tokens Caller-owned argument tokens.
   * @return A view over @p tokens with no program name.
   */
  [[nodiscard]] static constexpr auto from_arguments(std::span<std::string_view const> tokens) -> borrowed_arguments {
    borrowed_arguments result{};
    result._sv_tokens = tokens.data();
    result._count     = tokens.size();
    return result;
  }

  /**
   * @brief Adapt a span of argument views with an explicit program name.
   * @param program_name The program-name element to expose separately.
   * @param tokens Caller-owned argument tokens (program name already removed).
   * @return A view over @p tokens carrying @p program_name.
   */
  [[nodiscard]] static constexpr auto from_arguments(std::string_view program_name, std::span<std::string_view const> tokens)
      -> borrowed_arguments {
    borrowed_arguments result{};
    result._program_name = program_name;
    result._sv_tokens    = tokens.data();
    result._count        = tokens.size();
    return result;
  }

  /**
   * @brief The program-name element.
   * @return The `argv[0]`-style program name, or an empty view when the source
   *         supplied none.
   */
  [[nodiscard]] constexpr auto program_name() const -> std::string_view {
    return _program_name;
  }

  /**
   * @brief The number of argument tokens, excluding the program name.
   * @return The token count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return _count;
  }

  /**
   * @brief Report whether there are no argument tokens.
   * @return True when @ref size is zero; the program name is not considered.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return _count == 0U;
  }

  /**
   * @brief Access one argument token.
   * @param index Zero-based token position; must be less than @ref size.
   * @return A borrowed view of the token, aliasing caller storage.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> std::string_view {
    return token_at(index);
  }

  /**
   * @brief Access one argument token with bounds checking.
   * @param index Zero-based token position.
   * @return The token view, or `std::nullopt` when @p index is out of range.
   */
  [[nodiscard]] constexpr auto at(std::size_t index) const -> std::optional<std::string_view> {
    if (index >= _count) {
      return std::nullopt;
    }
    return token_at(index);
  }

  /**
   * @brief Produce a sub-view over the tokens from @p offset onward.
   *
   * The result carries no program name and shares this view's backing storage,
   * so it is subject to the same lifetime contract. An @p offset at or beyond
   * @ref size yields an empty view. This is the seam a later passthrough or
   * remaining-tail stage uses to hand back an exact borrowed tail.
   *
   * @param offset First token index to include.
   * @return A borrowed view over `[offset, size)`.
   */
  [[nodiscard]] constexpr auto subview(std::size_t offset) const -> borrowed_arguments {
    std::size_t const  clamped = offset < _count ? offset : _count;
    borrowed_arguments result{};
    result._count = _count - clamped;
    if (_c_tokens != nullptr) {
      result._c_tokens = result._count == 0U ? nullptr : _c_tokens + clamped;
    } else {
      result._sv_tokens = _sv_tokens == nullptr ? nullptr : _sv_tokens + clamped;
    }
    return result;
  }

  /**
   * @brief Compare two views by program name and observable token sequence.
   * @param other The view to compare against.
   * @return True when both expose the same program name and the same ordered
   *         token contents, regardless of backing representation.
   */
  [[nodiscard]] constexpr auto operator==(borrowed_arguments const& other) const -> bool {
    if (_program_name != other._program_name || _count != other._count) {
      return false;
    }
    for (std::size_t index = 0; index < _count; ++index) {
      if (token_at(index) != other.token_at(index)) {
        return false;
      }
    }
    return true;
  }

private:
  /**
   * @brief Materialize the token at @p index from whichever backing is active.
   * @param index Zero-based token position; caller guarantees it is in range.
   * @return The token view; a null C-string element yields an empty view.
   */
  [[nodiscard]] constexpr auto token_at(std::size_t index) const -> std::string_view {
    if (_c_tokens != nullptr) {
      char const* const text = _c_tokens[index];
      return text != nullptr ? std::string_view{text} : std::string_view{};
    }
    return _sv_tokens[index];
  }
};

/**
 * @brief A bounded, forward cursor over a @ref borrowed_arguments token stream.
 *
 * The cursor is a small value type holding a non-owning pointer to a
 * @ref borrowed_arguments and a current token index. It is the interface the
 * runtime parser uses to peek, advance, and measure remaining input without
 * copying or allocating. Movement is forward-only and bounded by the token
 * count; there is no dynamic storage and no recursion proportional to input.
 *
 * @par Lifetime contract
 * A cursor borrows its @ref borrowed_arguments, which in turn borrows caller
 * storage. The cursor — and every token view it returns — is valid only while
 * both remain alive. See @ref borrowed_arguments for the underlying contract.
 */
export class argument_cursor {
  /** @brief The borrowed token source, or null for a default cursor. */
  borrowed_arguments const* _arguments{nullptr};
  /** @brief Index of the next token to observe. */
  std::size_t _index{0};

public:
  /** @brief Construct an empty cursor with no token source. */
  constexpr argument_cursor() = default;

  /**
   * @brief Construct a cursor positioned at the first token of @p arguments.
   * @param arguments The token source; must outlive the cursor.
   */
  constexpr explicit argument_cursor(borrowed_arguments const& arguments) : _arguments{&arguments} {
  }

  /**
   * @brief The index of the next token to be observed.
   * @return The number of tokens already advanced past.
   */
  [[nodiscard]] constexpr auto index() const -> std::size_t {
    return _index;
  }

  /**
   * @brief The number of tokens not yet consumed.
   * @return The count of tokens from the current position to the end.
   */
  [[nodiscard]] constexpr auto remaining() const -> std::size_t {
    if (_arguments == nullptr) {
      return 0U;
    }
    return _arguments->size() - _index;
  }

  /**
   * @brief Report whether every token has been consumed.
   * @return True when no tokens remain.
   */
  [[nodiscard]] constexpr auto exhausted() const -> bool {
    return remaining() == 0U;
  }

  /**
   * @brief Observe the current token without consuming it.
   * @pre The cursor is not @ref exhausted.
   * @return A borrowed view of the token at the current position.
   */
  [[nodiscard]] constexpr auto peek() const -> std::string_view {
    return (*_arguments)[_index];
  }

  /**
   * @brief Observe a token ahead of the current position without consuming.
   * @param offset Distance ahead of the current token; zero is @ref peek.
   * @return The token view, or `std::nullopt` when the lookahead is out of
   *         range.
   */
  [[nodiscard]] constexpr auto peek(std::size_t offset) const -> std::optional<std::string_view> {
    if (offset >= remaining()) {
      return std::nullopt;
    }
    return (*_arguments)[_index + offset];
  }

  /**
   * @brief Consume and return the current token, advancing the cursor.
   * @pre The cursor is not @ref exhausted.
   * @return A borrowed view of the consumed token.
   */
  constexpr auto advance() -> std::string_view {
    std::string_view const token = (*_arguments)[_index];
    ++_index;
    return token;
  }

  /**
   * @brief Consume the current token if one remains.
   * @return The consumed token view, or `std::nullopt` when exhausted.
   */
  constexpr auto try_advance() -> std::optional<std::string_view> {
    if (exhausted()) {
      return std::nullopt;
    }
    return advance();
  }

  /**
   * @brief A borrowed view over the tokens not yet consumed.
   *
   * The result is the exact remaining tail as a @ref borrowed_arguments with no
   * program name, sharing the source's backing storage. This is the seam a
   * later passthrough stage uses to return remaining arguments verbatim.
   *
   * @return A view over the unconsumed tokens; empty when @ref exhausted.
   */
  [[nodiscard]] constexpr auto remaining_view() const -> borrowed_arguments {
    if (_arguments == nullptr) {
      return {};
    }
    return _arguments->subview(_index);
  }
};

} // namespace etcli
