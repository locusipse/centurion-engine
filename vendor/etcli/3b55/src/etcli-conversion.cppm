/// @file etcli-conversion.cppm
/// @brief Convert argument text to typed values.
///
/// The value_parser contract uses conversion_error to describe invalid input and the
/// position where conversion failed.

export module etcli:conversion;

import :names;
import :declaration;
import std;

namespace etcli {

/**
 * @brief Stable category for a built-in value-conversion failure.
 */
export enum class conversion_error_category {
  invalid,       ///< The token is empty, malformed, or contains trailing input.
  out_of_range,  ///< The numeric token is outside the destination type's range.
  non_finite,    ///< The floating token denotes infinity or a NaN.
  unknown_choice ///< The token is not a member of the declared choice set.
};

/**
 * @brief A small structured failure returned by built-in converters.
 *
 * The position is a byte offset into the borrowed input token. For malformed
 * input it identifies the first unconsumed byte; for range and non-finite
 * failures it is the token length because the complete spelling was consumed.
 */
export struct conversion_error {
  /** @brief Stable failure category. */
  conversion_error_category category_{};
  /** @brief Byte offset into the input token associated with the failure. */
  std::size_t position_{};

  /**
   * @brief Compare two conversion failures.
   * @return True when category and input position are equal.
   */
  constexpr auto operator==(conversion_error const&) const -> bool = default;
};

/**
 * @brief Canonical identity of a value in a declared choice set.
 *
 * The index addresses the declaration's ordered choice metadata and owns no
 * text. Use `choice_name` with the same metadata to inspect its canonical
 * spelling.
 */
export struct choice_value {
  /** @brief Zero-based index in the declaration's choice candidates. */
  std::size_t index_{};

  /**
   * @brief Compare two choice identities.
   * @return True when both identify the same candidate index.
   */
  constexpr auto operator==(choice_value const&) const -> bool = default;
};

namespace detail {

template <typename Converter>
concept supported_parser_value = requires {
  typename Converter::value_type;
} && (!std::is_void_v<typename Converter::value_type>) && (!std::is_reference_v<typename Converter::value_type>);

template <supported_parser_value Converter>
using parser_result = std::expected<typename Converter::value_type, conversion_error>;

} // namespace detail

/**
 * @brief Contract for an allocation-free caller-supplied value converter.
 * @tparam Converter Immutable callable type that converts one borrowed token.
 *
 * A conforming converter exposes a non-void, non-reference `value_type` and is
 * callable through a const reference with one `std::string_view`. The call must
 * be `noexcept` and return exactly
 * `std::expected<value_type, conversion_error>`, so ordinary invalid input uses
 * the same structured failure seam as the fallible built-in converters.
 *
 * @note The concept checks the callable shape and non-throwing boundary. The
 * converter author is responsible for the semantic requirements: invocation
 * for a given converter value and token is deterministic, the call performs no
 * dynamic allocation, and any view in the returned value does not outlive the
 * input or converter storage that it aliases.
 */
export template <typename Converter>
concept value_parser = detail::supported_parser_value<Converter> && requires(Converter const& converter, std::string_view input) {
  { converter(input) } noexcept -> std::same_as<detail::parser_result<Converter>>;
};

/**
 * @brief Invoke a caller-supplied converter through the standard conversion seam.
 * @tparam Converter Deduced lvalue-reference type whose underlying type
 * satisfies `value_parser`.
 * @param converter Immutable converter value to invoke.
 * @param input Borrowed token whose storage remains owned by the caller.
 * @return The typed converted value, or a structured conversion failure.
 * @note The converter must be an lvalue and is invoked as const. This function
 * does not copy @p input. Views in a successful value may borrow either the
 * input storage or storage owned by the converter. Such views must not outlive
 * the corresponding input storage or converter object.
 */
export template <typename Converter>
  requires std::is_lvalue_reference_v<Converter&&> && (!std::is_volatile_v<std::remove_reference_t<Converter>>) &&
           value_parser<std::remove_cvref_t<Converter>>
constexpr auto convert_custom(Converter&& converter, std::string_view input) noexcept
    -> detail::parser_result<std::remove_cvref_t<Converter>> {
  using converter_type = std::remove_cvref_t<Converter>;
  return static_cast<converter_type const&>(converter)(input);
}

namespace detail {

template <typename Value>
constexpr auto convert_number(std::string_view input) -> std::expected<Value, conversion_error> {
  if (input.empty()) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, 0});
  }

  Value             value{};
  auto const* const begin      = input.data();
  auto const* const end        = begin + input.size();
  auto const        conversion = std::from_chars(begin, end, value);
  auto const        position   = static_cast<std::size_t>(conversion.ptr - begin);

  if (conversion.ptr != end) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, position});
  }
  if (conversion.ec == std::errc::result_out_of_range) {
    return std::unexpected(conversion_error{conversion_error_category::out_of_range, input.size()});
  }
  if (conversion.ec != std::errc{}) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, position});
  }
  return value;
}

constexpr auto matching_prefix_size(std::string_view input, std::string_view expected) -> std::size_t {
  std::size_t position{};
  while (position < input.size() && position < expected.size() && input[position] == expected[position]) {
    ++position;
  }
  return position;
}

} // namespace detail

/**
 * @brief Convert an exact lowercase boolean token.
 * @param input Borrowed token to convert; accepted spellings are `true` and `false`.
 * @return The boolean value, or a structured invalid-input failure.
 */
export constexpr auto convert_boolean(std::string_view input) -> std::expected<bool, conversion_error> {
  if (input == "true") {
    return true;
  }
  if (input == "false") {
    return false;
  }
  auto const position = std::max(detail::matching_prefix_size(input, "true"), detail::matching_prefix_size(input, "false"));
  return std::unexpected(conversion_error{conversion_error_category::invalid, position});
}

/**
 * @brief Convert a base-10 signed integer with checked range and full-token consumption.
 * @param input Borrowed token to convert.
 * @return The converted 64-bit value, or a structured conversion failure.
 */
export constexpr auto convert_signed_integer(std::string_view input) -> std::expected<std::int64_t, conversion_error> {
  return detail::convert_number<std::int64_t>(input);
}

/**
 * @brief Convert a base-10 unsigned integer with checked range and full-token consumption.
 * @param input Borrowed token to convert.
 * @return The converted 64-bit value, or a structured conversion failure.
 */
export constexpr auto convert_unsigned_integer(std::string_view input) -> std::expected<std::uint64_t, conversion_error> {
  return detail::convert_number<std::uint64_t>(input);
}

/**
 * @brief Convert a locale-independent finite double with full-token consumption.
 * @param input Borrowed token to convert.
 * @return The converted finite value, or a structured conversion failure.
 */
export constexpr auto convert_floating(std::string_view input) -> std::expected<double, conversion_error> {
  auto converted = detail::convert_number<double>(input);
  if (converted && !std::isfinite(*converted)) {
    return std::unexpected(conversion_error{conversion_error_category::non_finite, input.size()});
  }
  return converted;
}

/**
 * @brief Preserve a text token as a borrowed view without interpretation.
 * @param input Borrowed token to preserve.
 * @return The same view, including an empty view.
 */
export constexpr auto convert_text(std::string_view input) -> std::string_view {
  return input;
}

namespace detail {

constexpr auto is_blank(char character) -> bool {
  return character == ' ' || character == '\t';
}

// The nanoseconds in one duration unit, or zero when the spelling is no unit.
// Case-sensitive, as etcli-zig's.
constexpr auto duration_unit_nanoseconds(std::string_view unit) -> std::uint64_t {
  if (unit.empty() || unit == "s") {
    return 1'000'000'000;
  }
  if (unit == "ns") {
    return 1;
  }
  if (unit == "us") {
    return 1'000;
  }
  if (unit == "ms") {
    return 1'000'000;
  }
  if (unit == "m") {
    return 60ULL * 1'000'000'000;
  }
  if (unit == "h") {
    return 3600ULL * 1'000'000'000;
  }
  return 0;
}

} // namespace detail

/**
 * @brief Convert a duration into `std::chrono::nanoseconds`.
 *
 * A duration is one or more ASCII digits, then optional spaces or tabs, then an
 * optional unit (`ns`, `us`, `ms`, `s`, `m` or `h`, case-sensitive), then
 * optional spaces or tabs. A number with no unit is seconds, so `7`, `7s` and
 * `7 s` are the same. Empty text, no leading digit, an unknown unit, a fraction
 * (`1.5h`), a sign and a compound value (`1h30m`) are `invalid`, with the byte
 * offset of the first byte that does not fit; a value beyond
 * `std::chrono::nanoseconds::max()` is `out_of_range`, with the token length.
 * The syntax is etcli-zig's.
 *
 * @param input Borrowed token to convert.
 * @return The duration, or a structured conversion failure.
 */
export constexpr auto convert_duration(std::string_view input) -> std::expected<std::chrono::nanoseconds, conversion_error> {
  std::size_t position = 0;

  std::uint64_t number   = 0;
  bool          overflow = false;
  while (position < input.size() && input[position] >= '0' && input[position] <= '9') {
    auto const digit = static_cast<std::uint64_t>(input[position] - '0');
    if (number > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
      overflow = true;
    } else {
      number = number * 10 + digit;
    }
    ++position;
  }
  if (position == 0) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, 0});
  }

  while (position < input.size() && detail::is_blank(input[position])) {
    ++position;
  }

  auto const unit_begin = position;
  while (position < input.size() &&
         ((input[position] >= 'a' && input[position] <= 'z') || (input[position] >= 'A' && input[position] <= 'Z'))) {
    ++position;
  }
  auto const factor = detail::duration_unit_nanoseconds(input.substr(unit_begin, position - unit_begin));
  if (factor == 0) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, unit_begin});
  }

  while (position < input.size() && detail::is_blank(input[position])) {
    ++position;
  }
  if (position != input.size()) {
    return std::unexpected(conversion_error{conversion_error_category::invalid, position});
  }

  auto const limit = static_cast<std::uint64_t>(std::numeric_limits<std::chrono::nanoseconds::rep>::max());
  if (overflow || number > limit / factor) {
    return std::unexpected(conversion_error{conversion_error_category::out_of_range, input.size()});
  }
  return std::chrono::nanoseconds{static_cast<std::chrono::nanoseconds::rep>(number * factor)};
}

/**
 * @brief Preserve a path token as a borrowed view without interpretation.
 *
 * A path is never checked against the file system, so any text converts,
 * including the empty text.
 *
 * @param input Borrowed token to preserve.
 * @return The same view.
 */
export constexpr auto convert_path(std::string_view input) -> std::string_view {
  return input;
}

/**
 * @brief Convert a token to the canonical identity of a declared choice.
 * @tparam Caps Capacity profile of the declaration metadata.
 * @param input Borrowed token to match exactly.
 * @param metadata Choice completion metadata from the argument declaration.
 * @return The candidate index, or a structured unknown-choice failure.
 */
export template <capacities Caps>
constexpr auto convert_choice(std::string_view input, completion<Caps> const& metadata)
    -> std::expected<choice_value, conversion_error> {
  if (metadata.kind_ != completion_kind::choices) {
    return std::unexpected(conversion_error{conversion_error_category::unknown_choice, 0});
  }
  for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
    if (metadata.candidates_[index].view() == input) {
      return choice_value{index};
    }
  }
  return std::unexpected(conversion_error{conversion_error_category::unknown_choice, 0});
}

namespace detail {

// Whether a token has the decimal spelling convert_floating accepts: an optional
// '-', digits with an optional fraction (at least one digit in all), and an
// optional exponent. The pinned libc++ does not evaluate floating from_chars in
// a constant expression, so declaration validation, which is consteval, checks a
// floating default by spelling. A spelling that is well formed but out of range
// (`1e999`) passes here and is reported by convert_floating when the default is
// applied.
constexpr auto is_floating_spelling(std::string_view input) -> bool {
  std::size_t position = 0;
  auto const  digits   = [&input, &position] {
    std::size_t count = 0;
    while (position < input.size() && input[position] >= '0' && input[position] <= '9') {
      ++position;
      ++count;
    }
    return count;
  };
  if (position < input.size() && input[position] == '-') {
    ++position;
  }
  std::size_t mantissa = digits();
  if (position < input.size() && input[position] == '.') {
    ++position;
    mantissa += digits();
  }
  if (mantissa == 0) {
    return false;
  }
  if (position < input.size() && (input[position] == 'e' || input[position] == 'E')) {
    ++position;
    if (position < input.size() && (input[position] == '+' || input[position] == '-')) {
      ++position;
    }
    if (digits() == 0) {
      return false;
    }
  }
  return position == input.size();
}

// Whether a token converts as the given kind, by the converter that kind names
// (a floating token by its spelling, as above). Declaration validation uses it
// to reject a default that would fail at the moment it is applied (SPEC-VAL-8),
// so a default is not a run-time error.
template <capacities Caps>
constexpr auto converts_as(value_kind kind, std::string_view input, completion<Caps> const& metadata) -> bool {
  switch (kind) {
  case value_kind::boolean:
    return convert_boolean(input).has_value();
  case value_kind::signed_integer:
    return convert_signed_integer(input).has_value();
  case value_kind::unsigned_integer:
    return convert_unsigned_integer(input).has_value();
  case value_kind::floating:
    return is_floating_spelling(input);
  case value_kind::duration:
    return convert_duration(input).has_value();
  case value_kind::text:
  case value_kind::path:
    return true;
  case value_kind::choice:
    return convert_choice(input, metadata).has_value();
  }
  return false;
}

// The outcome of checking a token against a choice's candidates at parse time.
// `member_` is true when the token equals one candidate exactly. Otherwise
// `suggestion_` is the index of the candidate nearest to it within edit distance
// 2 (the first declared on a tie), or `npos` when none is that close. The index,
// not the text, is what an error carries: the candidate text lives in the
// declaration, so the error stays a small value and the renderer reads the text
// from the tree.
struct choice_check {
  bool        member_{false};
  std::size_t suggestion_{npos};
};

// The distance between @p left and @p right when it is at most @p bound, or
// `bound + 1` when it is larger. Two-row dynamic programme over fixed arrays of
// `Capacity + 1` entries, where `Capacity` bounds @p right (a candidate, so at
// most `max_text_`); @p left is first rejected by length when it is more than
// @p bound longer or shorter, so it never exceeds `Capacity + bound`. No
// allocation, constant-evaluable.
template <std::size_t Capacity>
constexpr auto bounded_edit_distance(std::string_view left, std::string_view right, std::size_t bound) -> std::size_t {
  auto const far = bound + 1;
  if (left.size() > right.size() + bound || right.size() > left.size() + bound || right.size() > Capacity) {
    return far;
  }
  std::array<std::size_t, Capacity + 1> previous{};
  std::array<std::size_t, Capacity + 1> current{};
  for (std::size_t column = 0; column <= right.size(); ++column) {
    previous[column] = column;
  }
  for (std::size_t row = 0; row < left.size(); ++row) {
    current[0]    = row + 1;
    auto smallest = current[0];
    for (std::size_t column = 0; column < right.size(); ++column) {
      auto const substitution = previous[column] + (left[row] == right[column] ? 0U : 1U);
      auto const deletion     = previous[column + 1] + 1;
      auto const insertion    = current[column] + 1;
      current[column + 1]     = std::min({substitution, deletion, insertion});
      smallest                = std::min(smallest, current[column + 1]);
    }
    if (smallest > bound) {
      return far;
    }
    previous = current;
  }
  return previous[right.size()] <= bound ? previous[right.size()] : far;
}

// Check a token against a `choices` completion. A completion of another kind has
// no candidates, so nothing is a member and nothing is suggested.
template <capacities Caps>
constexpr auto check_choice(std::string_view token, completion<Caps> const& metadata) -> choice_check {
  choice_check result{};
  if (metadata.kind_ != completion_kind::choices) {
    return result;
  }
  constexpr std::size_t bound = 2;
  std::size_t           best  = bound + 1;
  for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
    auto const candidate = metadata.candidates_[index].view();
    if (candidate == token) {
      return choice_check{.member_ = true, .suggestion_ = npos};
    }
    auto const distance = bounded_edit_distance<Caps.max_text_>(token, candidate, bound);
    if (distance < best) {
      best               = distance;
      result.suggestion_ = index;
    }
  }
  return result;
}

} // namespace detail

/**
 * @brief Inspect the canonical spelling of a converted choice identity.
 * @tparam Caps Capacity profile of the declaration metadata.
 * @param value Choice identity returned by `convert_choice`.
 * @param metadata The same choice metadata used for conversion.
 * @return A view borrowed from immutable declaration metadata.
 * @pre @p value was returned for @p metadata and its index remains in range.
 */
export template <capacities Caps>
constexpr auto choice_name(choice_value value, completion<Caps> const& metadata) -> std::string_view {
  return metadata.candidates_[value.index_].view();
}

} // namespace etcli
