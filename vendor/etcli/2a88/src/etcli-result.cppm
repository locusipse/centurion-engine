/// @file etcli-result.cppm
/// @brief Derive typed result fields and storage from a command tree.
///
/// command_result selects the result type for a command. An out-of-range command index
/// fails at compile time.

export module etcli:result;

import :declaration;
import :conversion;
import std;

// ---------------------------------------------------------------------------
// Command-specific typed result derivation
//
// The hybrid declaration fixes this surface: the canonical structural tree is threaded by
// reference (`auto const&`) and each command yields a tuple containing its local options
// followed by its local positionals. This partition derives that storage type
// and the caller storage the repeated fields live in; `:actions` populates it
// (`result_from`). The existing parse_state remains the matched-
// command representation; its pre-order command_index selects the corresponding
// command_result<Tree, Index> without a runtime string map or dispatch coupling.
//
// A field is the scalar of its value kind, with two exceptions: the
// field of an `append` option or a variadic positional is a `std::span` over
// storage the caller owns (the runtime allocates nothing, and a fixed array
// sized for the largest case would copy every value), and the field of a
// `count` option is a `std::uint64_t`, because a `bool` cannot hold a count.
// ---------------------------------------------------------------------------

namespace etcli {

namespace detail {

template <value_kind Kind>
consteval auto result_scalar_type() {
  if constexpr (Kind == value_kind::boolean) {
    return std::type_identity<bool>{};
  } else if constexpr (Kind == value_kind::signed_integer) {
    return std::type_identity<std::int64_t>{};
  } else if constexpr (Kind == value_kind::unsigned_integer) {
    return std::type_identity<std::uint64_t>{};
  } else if constexpr (Kind == value_kind::floating) {
    return std::type_identity<double>{};
  } else if constexpr (Kind == value_kind::duration) {
    return std::type_identity<std::chrono::nanoseconds>{};
  } else if constexpr (Kind == value_kind::text || Kind == value_kind::path) {
    return std::type_identity<std::string_view>{};
  } else {
    return std::type_identity<choice_value>{};
  }
}

// Convert one token as the given kind, with the converter that kind names. One
// dispatch serves option occurrences, positional tokens and declared defaults,
// so the three can never disagree about what a kind accepts.
template <value_kind Kind, capacities Caps>
constexpr auto convert_value(std::string_view input, completion<Caps> const& metadata)
    -> std::expected<typename decltype(result_scalar_type<Kind>())::type, conversion_error> {
  if constexpr (Kind == value_kind::boolean) {
    return convert_boolean(input);
  } else if constexpr (Kind == value_kind::signed_integer) {
    return convert_signed_integer(input);
  } else if constexpr (Kind == value_kind::unsigned_integer) {
    return convert_unsigned_integer(input);
  } else if constexpr (Kind == value_kind::floating) {
    return convert_floating(input);
  } else if constexpr (Kind == value_kind::duration) {
    return convert_duration(input);
  } else if constexpr (Kind == value_kind::text) {
    return convert_text(input);
  } else if constexpr (Kind == value_kind::path) {
    return convert_path(input);
  } else {
    return convert_choice(input, metadata);
  }
}

template <auto const& Tree, std::size_t Command, std::size_t Index,
          bool Valid = (Command < Tree.size()) && (Index < Tree.nodes_[Command].option_count_)>
struct option_result_derivation {
  static_assert(Valid, "etcli typed result: option index out of range");
};

template <auto const& Tree, std::size_t Command, std::size_t Index>
struct option_result_derivation<Tree, Command, Index, true> {
  using value                    = typename decltype(result_scalar_type<Tree.nodes_[Command].options_[Index].value_>())::type;
  static constexpr auto action   = effective_action(Tree.nodes_[Command].options_[Index]);
  static constexpr bool repeated = action == option_action::append;
  static constexpr bool counted  = action == option_action::count;
  using type = std::conditional_t<repeated, std::span<value>, std::conditional_t<counted, std::uint64_t, value>>;
};

template <auto const& Tree, std::size_t Command, std::size_t Index,
          bool Valid = (Command < Tree.size()) && (Index < Tree.nodes_[Command].positional_count_)>
struct positional_result_derivation {
  static_assert(Valid, "etcli typed result: positional index out of range");
};

template <auto const& Tree, std::size_t Command, std::size_t Index>
struct positional_result_derivation<Tree, Command, Index, true> {
  using value                    = typename decltype(result_scalar_type<Tree.nodes_[Command].positionals_[Index].value_>())::type;
  static constexpr bool repeated = Tree.nodes_[Command].positionals_[Index].maximum_count_ > 1;
  using type                     = std::conditional_t<repeated, std::span<value>, value>;
};

template <auto const& Tree, std::size_t Command, std::size_t... Options, std::size_t... Positionals>
consteval auto command_result_type(std::index_sequence<Options...>, std::index_sequence<Positionals...>)
    -> std::tuple<typename option_result_derivation<Tree, Command, Options>::type...,
                  typename positional_result_derivation<Tree, Command, Positionals>::type...>;

template <auto const& Tree, std::size_t Command, bool Valid = (Command < Tree.size())>
struct command_result_derivation {
  static_assert(Valid, "etcli typed result: command index out of range");
};

template <auto const& Tree, std::size_t Command>
struct command_result_derivation<Tree, Command, true> {
  using type = decltype(command_result_type<Tree, Command>(std::make_index_sequence<Tree.nodes_[Command].option_count_>{},
                                                           std::make_index_sequence<Tree.nodes_[Command].positional_count_>{}));
};

} // namespace detail

/**
 * @brief The scalar result type selected by one declaration value kind.
 *
 * Boolean, signed integer, unsigned integer, floating, duration, text, path, and
 * choice kinds map respectively to `bool`, `std::int64_t`, `std::uint64_t`,
 * `double`, `std::chrono::nanoseconds`, borrowed `std::string_view` (text and
 * path alike), and `choice_value`.
 *
 * @tparam Kind Declaration value category to map.
 */
export template <value_kind Kind>
using value_result_type = typename decltype(detail::result_scalar_type<Kind>())::type;

/**
 * @brief The scalar one option's occurrences convert to, whatever its action.
 *
 * This is `value_result_type` of the option's value kind. It is the element
 * type of an `append` option's storage and the value type of an option's
 * `option_action_state`; for a `count` option it is `bool`, and the count
 * itself is the `std::uint64_t` of `option_result_type`.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the option.
 * @tparam Index Zero-based local option index.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Index>
using option_value_type = typename detail::option_result_derivation<Tree, Command, Index>::value;

/**
 * @brief The scalar one positional's tokens convert to.
 *
 * The element type of a variadic positional's storage.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the positional.
 * @tparam Index Zero-based local positional index.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Index>
using positional_value_type = typename detail::positional_result_derivation<Tree, Command, Index>::value;

/**
 * @brief The typed field for one option in the canonical declaration tree.
 *
 * The scalar of the option's value kind, except that an `append` option's field
 * is a `std::span` of that scalar over caller storage and a `count` option's
 * field is a `std::uint64_t`.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the option.
 * @tparam Index Zero-based local option index.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Index>
using option_result_type = typename detail::option_result_derivation<Tree, Command, Index>::type;

/**
 * @brief The typed field for one positional in the canonical declaration tree.
 *
 * The scalar of the positional's value kind, or a `std::span` of it over caller
 * storage when the positional is variadic (`maximum_count_` above one).
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the positional.
 * @tparam Index Zero-based local positional index.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Index>
using positional_result_type = typename detail::positional_result_derivation<Tree, Command, Index>::type;

/**
 * @brief Typed storage derived for one command in a declaration tree.
 *
 * The tuple contains the command's local options in declaration order followed
 * by its local positionals in declaration order. Its field types come from the
 * declaration itself, so a caller uses the matched pre-order index reported by
 * `parse_state::command_index()` to select the corresponding specialization
 * without a runtime string map. `result_from` fills it from a parse. Text fields
 * and the spans of repeated fields borrow caller-owned storage (the input and a
 * `result_storage`); the result must not outlive either. The tuple owns only
 * fixed-size scalars and spans and performs no allocation.
 *
 * This type is independent of callable dispatch.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command whose result is derived.
 */
export template <auto const& Tree, std::size_t Command>
using command_result = typename detail::command_result_derivation<Tree, Command>::type;

/**
 * @brief The default element capacity of an `append` option's result storage.
 *
 * Equal to the default bound on option occurrences in one parse, so an `append`
 * option can never hold more values than a default parse can record.
 */
export inline constexpr std::size_t default_result_append_capacity = 32;

namespace detail {

template <auto const& Tree, std::size_t Command, std::size_t AppendCapacity, std::size_t... Options, std::size_t... Positionals>
consteval auto result_storage_types(std::index_sequence<Options...>, std::index_sequence<Positionals...>)
    -> std::pair<std::tuple<std::array<typename option_result_derivation<Tree, Command, Options>::value,
                                       option_result_derivation<Tree, Command, Options>::repeated ? AppendCapacity : 0>...>,
                 std::tuple<std::array<typename positional_result_derivation<Tree, Command, Positionals>::value,
                                       positional_result_derivation<Tree, Command, Positionals>::repeated
                                           ? Tree.nodes_[Command].positionals_[Positionals].maximum_count_
                                           : 0>...>>;

template <auto const& Tree, std::size_t Command, std::size_t AppendCapacity>
using result_storage_pair = decltype(result_storage_types<Tree, Command, AppendCapacity>(
    std::make_index_sequence<Tree.nodes_[Command].option_count_>{},
    std::make_index_sequence<Tree.nodes_[Command].positional_count_>{}));

} // namespace detail

/**
 * @brief Caller-owned storage for the repeated fields of one command's result.
 *
 * Holds one array per option and per positional of the command, indexed like the
 * fields of `command_result`. An array is empty unless its field is repeated:
 * an `append` option's holds @p AppendCapacity values, and a variadic
 * positional's holds its `maximum_count_`, which the parser never exceeds, so a
 * variadic positional cannot overflow its storage. An `append` option that
 * receives more than @p AppendCapacity values fails with `capacity_exceeded`,
 * never truncation. The spans in the result borrow this object: it must outlive
 * the result.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command whose result the storage backs.
 * @tparam AppendCapacity Values each `append` option can hold.
 */
export template <auto const& Tree, std::size_t Command, std::size_t AppendCapacity = default_result_append_capacity>
struct result_storage {
  /** @brief One array per option, in declaration order. */
  typename detail::result_storage_pair<Tree, Command, AppendCapacity>::first_type options_{};
  /** @brief One array per positional, in declaration order. */
  typename detail::result_storage_pair<Tree, Command, AppendCapacity>::second_type positionals_{};
};

} // namespace etcli
