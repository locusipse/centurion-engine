/// @file etcli-actions.cppm
/// @brief Apply parsed option and positional occurrences to typed fields.
///
/// apply_option_action and apply_positional report conversion or capacity failures through
/// option_action_error.

export module etcli:actions;

import :conversion;
import :declaration;
import :option_grammar;
import :positional_grammar;
import :parse_state;
import :result;
import :validation;
import std;

namespace etcli {

/**
 * @brief Stable category for a failure while applying option occurrences.
 */
export enum class option_action_error_category {
  conversion_failed, ///< A value-bearing occurrence could not be converted.
  capacity_exceeded, ///< Caller-supplied append storage could not hold another value.
  counter_overflow   ///< A bounded count destination cannot represent the exact count.
};

/**
 * @brief Structured failure from allocation-free option or positional action application.
 *
 * A positional failure (`apply_positional`) names the command and the
 * positional, and leaves @ref option_index_ at `npos`.
 *
 * The declaration identity is the declaring command/option pair recorded by the
 * raw occurrence, including when the option was inherited. Token text remains
 * available through the caller-owned parse state; this value stores only stable
 * identity, conversion detail, and append-capacity detail.
 */
export struct option_action_error {
  /** @brief Failure category. */
  option_action_error_category category_{};
  /** @brief Conversion detail when @ref category_ is conversion_failed. */
  conversion_error conversion_{};
  /** @brief Index of the argv token whose occurrence failed. */
  std::size_t token_index_{};
  /** @brief Pre-order index of the command declaring the option. */
  std::size_t command_index_{npos};
  /** @brief Local index of the option within its declaring command; `npos` for a positional failure. */
  std::size_t option_index_{npos};
  /** @brief Local index of the positional within its command; `npos` for an option failure. */
  std::size_t positional_index_{npos};
  /** @brief Total number of occurrences matching the requested option. */
  std::size_t matched_count_{};
  /** @brief Number of append values written before failure; zero for other actions. */
  std::size_t written_count_{};
  /** @brief Total append capacity required; zero for non-append failures. */
  std::size_t required_capacity_{};
  /** @brief Append capacity supplied by the caller; zero for non-append failures. */
  std::size_t available_capacity_{};
  /** @brief Largest value representable by a bounded counter; zero otherwise. */
  std::uintmax_t counter_limit_{};

  /**
   * @brief Compare two action failures by their structured contents.
   * @return True when every field is equal.
   */
  constexpr auto operator==(option_action_error const&) const -> bool = default;
};

/**
 * @brief Staged result of applying one declared option's action.
 *
 * `set`, `set_true`, and `set_false` expose their scalar through @ref value;
 * `append` exposes the populated prefix of caller-owned storage through
 * @ref values; and every action exposes its matched occurrence count. The
 * appended span and any text scalar borrow caller storage. An absent argument
 * holds its declared default, or the value type's default, with a count of zero
 * and @ref present false; `result_from` turns these states into the
 * fields of a `command_result`.
 *
 * @tparam Value Scalar conversion destination derived from the declaration.
 */
export template <typename Value>
struct option_action_state {
  /** @brief Scalar value produced by set or boolean flag actions. */
  Value value_{};
  /** @brief Populated caller-owned append storage, empty for other actions. */
  std::span<Value> values_{};
  /** @brief Number of matching occurrences applied. */
  std::size_t count_{};
  /** @brief Whether at least one matching occurrence was applied. */
  bool present_{};

  /**
   * @brief Inspect the scalar action value.
   * @return The last converted set value or boolean flag value; the declared
   *         default, or the value type's default, when absent; the value type's
   *         default when the action is append or count.
   */
  [[nodiscard]] constexpr auto value() const -> Value const& {
    return value_;
  }

  /**
   * @brief Inspect values written by an append action.
   * @return The populated prefix of caller-owned append storage; one element, the
   *         converted default, when an append option is absent and declares one.
   */
  [[nodiscard]] constexpr auto values() const -> std::span<Value const> {
    return values_;
  }

  /**
   * @brief Inspect how many matching occurrences were applied.
   * @return The exact bounded occurrence count.
   */
  [[nodiscard]] constexpr auto count() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Report whether the option occurred.
   * @return True when at least one matching occurrence was applied.
   */
  [[nodiscard]] constexpr auto present() const -> bool {
    return present_;
  }
};

namespace detail {

template <auto const& Tree, std::size_t Command, std::size_t Option>
[[nodiscard]] constexpr auto convert_option_occurrence(std::string_view input)
    -> std::expected<option_value_type<Tree, Command, Option>, conversion_error> {
  return convert_value<Tree.nodes_[Command].options_[Option].value_>(input, Tree.nodes_[Command].options_[Option].completion_);
}

template <auto const& Tree, std::size_t Command, std::size_t Positional>
[[nodiscard]] constexpr auto convert_positional_token(std::string_view input)
    -> std::expected<positional_value_type<Tree, Command, Positional>, conversion_error> {
  return convert_value<Tree.nodes_[Command].positionals_[Positional].value_>(
      input, Tree.nodes_[Command].positionals_[Positional].completion_);
}

} // namespace detail

/**
 * @brief Apply all raw occurrences for one declared option without allocation.
 *
 * Occurrences are filtered by their declaring command/option identity, so the
 * same call works for local options and for an ancestor option inherited by the
 * matched command. `set` converts each occurrence and retains the last value;
 * `append` converts in input order into @p append_storage; `count` records the
 * exact bounded occurrence count; and `set_true`/`set_false` set their boolean
 * scalar on occurrence. An empty occurrence set succeeds with the option's
 * declared default converted by its value kind, or with default-initialized
 * state when it declares none; the state then has a count of zero and is not
 * present, and an `append` option's one default value is written to
 * @p append_storage (a capacity failure when that is empty).
 * The count cannot wrap: it never exceeds the representable size of the input
 * span. A separately bounded counter destination and its overflow category are
 * intentionally left to the checked-counter result policy.
 *
 * Append capacity is supplied explicitly by the caller. The implementation
 * first counts matching occurrences without converting or writing. If the total
 * exceeds the supplied capacity, capacity failure takes precedence over any
 * conversion failure and no values are written. Otherwise conversion proceeds
 * in input order. A later conversion failure leaves the valid converted prefix
 * in caller storage and reports its exact length through
 * `option_action_error::written_count_`, together with the total matching
 * count and append-capacity fields. For a non-append conversion failure,
 * `written_count_`, `required_capacity_`, and `available_capacity_` are zero;
 * `matched_count_` still reports the total matching occurrences.
 *
 * A declared default is checked at compile time (`coherent_defaults`), so
 * converting it cannot fail for a valid tree.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the option.
 * @tparam Option Zero-based local option index within @p Command.
 * @param occurrences Raw occurrences, normally `parse_state::options().occurrences()`.
 * @param append_storage Caller-owned bounded destination used only by append.
 * @return Applied staged state, or stable conversion/capacity failure context.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Option>
[[nodiscard]] constexpr auto apply_option_action(std::span<option_occurrence const>                  occurrences,
                                                 std::span<option_value_type<Tree, Command, Option>> append_storage = {})
    -> std::expected<option_action_state<option_value_type<Tree, Command, Option>>, option_action_error> {
  static_assert(coherent_actions(Tree), "etcli declaration: incoherent option action");
  static_assert(coherent_defaults(Tree), "etcli declaration: incoherent default value");

  using value_type                       = option_value_type<Tree, Command, Option>;
  constexpr auto                  action = effective_action(Tree.nodes_[Command].options_[Option]);
  constexpr auto                  kind   = Tree.nodes_[Command].options_[Option].value_;
  option_action_state<value_type> state{};

  std::size_t matched_count            = 0;
  std::size_t first_excess_token_index = 0;
  for (auto const& occurrence : occurrences) {
    if (occurrence.command_index() != Command || occurrence.option_index() != Option) {
      continue;
    }
    if constexpr (action == option_action::append) {
      if (matched_count == append_storage.size()) {
        first_excess_token_index = occurrence.token_index();
      }
    }
    ++matched_count;
  }

  if constexpr (action == option_action::append) {
    if (matched_count > append_storage.size()) {
      return std::unexpected(option_action_error{
          .category_           = option_action_error_category::capacity_exceeded,
          .token_index_        = first_excess_token_index,
          .command_index_      = Command,
          .option_index_       = Option,
          .matched_count_      = matched_count,
          .required_capacity_  = matched_count,
          .available_capacity_ = append_storage.size(),
      });
    }
  }

  for (auto const& occurrence : occurrences) {
    if (occurrence.command_index() != Command || occurrence.option_index() != Option) {
      continue;
    }

    state.present_ = true;
    if constexpr (action == option_action::set || action == option_action::append) {
      if constexpr (action == option_action::set) {
        if constexpr (kind == value_kind::boolean) {
          if (occurrence.negated()) {
            state.value_ = false;
            ++state.count_;
            continue;
          }
        }
        auto converted = detail::convert_option_occurrence<Tree, Command, Option>(occurrence.value());
        if (!converted) {
          return std::unexpected(option_action_error{
              .category_      = option_action_error_category::conversion_failed,
              .conversion_    = converted.error(),
              .token_index_   = occurrence.token_index(),
              .command_index_ = Command,
              .option_index_  = Option,
              .matched_count_ = matched_count,
          });
        }
        state.value_ = *converted;
      } else {
        auto converted = detail::convert_option_occurrence<Tree, Command, Option>(occurrence.value());
        if (!converted) {
          return std::unexpected(option_action_error{
              .category_           = option_action_error_category::conversion_failed,
              .conversion_         = converted.error(),
              .token_index_        = occurrence.token_index(),
              .command_index_      = Command,
              .option_index_       = Option,
              .matched_count_      = matched_count,
              .written_count_      = state.count_,
              .required_capacity_  = matched_count,
              .available_capacity_ = append_storage.size(),
          });
        }
        append_storage[state.count_] = *converted;
      }
    } else if constexpr (action == option_action::set_true) {
      // A bare `--x` is true, `--no-x` is false, and `--x=true` or `--x=false`
      // carries its value (the parse accepts no other text there).
      state.value_ = occurrence.has_value() ? occurrence.value() == "true" : !occurrence.negated();
    } else if constexpr (action == option_action::set_false) {
      state.value_ = false;
    }
    ++state.count_;
  }

  if constexpr (action == option_action::append) {
    state.values_ = append_storage.first(state.count_);
  }

  // An absent option holds its declared default. It is not an occurrence: the
  // count stays zero and the option is not present, so it neither satisfies a
  // required option nor a constraint group.
  auto const& declared = Tree.nodes_[Command].options_[Option];
  if constexpr (action == option_action::set_true) {
    // Validation allows a default here only as `true`, on a negatable option.
    if (matched_count == 0 && !declared.default_value_.empty()) {
      state.value_ = true;
    }
  } else if constexpr (action == option_action::set || action == option_action::append) {
    if (matched_count == 0 && !declared.default_value_.empty()) {
      auto converted = detail::convert_value<kind>(declared.default_value_.view(), declared.completion_);
      if (!converted) {
        return std::unexpected(option_action_error{
            .category_      = option_action_error_category::conversion_failed,
            .conversion_    = converted.error(),
            .command_index_ = Command,
            .option_index_  = Option,
        });
      }
      if constexpr (action == option_action::append) {
        if (append_storage.empty()) {
          return std::unexpected(option_action_error{
              .category_           = option_action_error_category::capacity_exceeded,
              .command_index_      = Command,
              .option_index_       = Option,
              .required_capacity_  = 1,
              .available_capacity_ = 0,
          });
        }
        append_storage[0] = *converted;
        state.values_     = append_storage.first(1);
      } else {
        state.value_ = *converted;
      }
    }
  }
  return state;
}

/**
 * @brief Apply a count action into an unsigned bounded destination transactionally.
 *
 * The exact matching occurrence count is staged in `std::size_t` first. If it
 * exceeds @p destination's representable maximum, the destination is unchanged
 * and a stable `option_action_error_category::counter_overflow` failure names
 * the declaring command, option, first unrepresentable occurrence token, exact
 * required count, and destination limit. Otherwise the exact count is assigned.
 *
 * @tparam Tree Canonical structural declaration.
 * @tparam Command Command declaring the count option.
 * @tparam Option Local option index.
 * @tparam Counter Mutable, non-volatile unsigned integral destination type other than `bool`.
 * @param occurrences Raw occurrences to filter by declaring identity.
 * @param destination Counter to assign only after the preflight succeeds.
 * @return The ordinary staged action state, or structured overflow detail.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Option, std::unsigned_integral Counter>
  requires(!std::same_as<std::remove_cv_t<Counter>, bool> && !std::is_const_v<Counter> && !std::is_volatile_v<Counter>)
[[nodiscard]] constexpr auto apply_option_action(std::span<option_occurrence const> occurrences, Counter& destination)
    -> std::expected<option_action_state<option_value_type<Tree, Command, Option>>, option_action_error> {
  static_assert(effective_action(Tree.nodes_[Command].options_[Option]) == option_action::count,
                "etcli option action: bounded counter requires count action");

  auto const staged = apply_option_action<Tree, Command, Option>(occurrences);
  if (!staged) {
    return std::unexpected(staged.error());
  }

  auto const     exact               = staged->count();
  constexpr auto limit               = std::numeric_limits<Counter>::max();
  constexpr auto counter_is_narrower = std::numeric_limits<Counter>::digits < std::numeric_limits<std::size_t>::digits;
  bool const     overflow            = counter_is_narrower && exact > static_cast<std::size_t>(limit);
  if (overflow) {
    std::size_t seen               = 0;
    std::size_t first_excess_token = 0;
    for (auto const& occurrence : occurrences) {
      if (occurrence.command_index() == Command && occurrence.option_index() == Option &&
          ++seen == static_cast<std::size_t>(limit) + 1U) {
        first_excess_token = occurrence.token_index();
        break;
      }
    }
    return std::unexpected(option_action_error{
        .category_      = option_action_error_category::counter_overflow,
        .token_index_   = first_excess_token,
        .command_index_ = Command,
        .option_index_  = Option,
        .matched_count_ = exact,
        .counter_limit_ = limit,
    });
  }

  destination = static_cast<Counter>(exact);
  return staged;
}

/**
 * @brief Staged result of applying one declared positional.
 *
 * The same shape as `option_action_state`: a single-valued positional exposes
 * its converted token (or its default) through `value()`, and a variadic one the
 * populated prefix of caller-owned storage through `values()`.
 *
 * @tparam Value Scalar conversion destination derived from the declaration.
 */
export template <typename Value>
using positional_action_state = option_action_state<Value>;

/**
 * @brief Apply the recorded tokens of one declared positional without allocation.
 *
 * The positional counterpart of `apply_option_action`. Tokens
 * are filtered by the positional's local index, so @p occurrences is normally
 * `parse_state::positionals().occurrences()` of a parse that selected
 * @p Command. Each token is converted by the positional's value kind. A single-valued positional keeps its converted
 * token in `value()`. A variadic positional (`maximum_count_` above one) writes
 * each converted token, in order, into @p append_storage and exposes the
 * populated prefix through `values()`; the parser never records more tokens than
 * `maximum_count_`, so storage of that size cannot overflow, and a smaller one
 * fails with `capacity_exceeded` before anything is written, as for an `append`
 * option. A positional no token filled holds its declared default converted by
 * its value kind, or the value type's default, with a count of zero and
 * `present()` false.
 *
 * A failed conversion reports `conversion_failed` with the conversion error and
 * the argv index of the token; the converted prefix of a variadic positional
 * stays in @p append_storage with its length in `written_count_`. The failure
 * names the command and the positional; its `option_index_` is `npos`.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the command declaring the positional.
 * @tparam Positional Zero-based local positional index within @p Command.
 * @param occurrences Raw positional occurrences of the selected command.
 * @param append_storage Caller-owned destination, used only by a variadic positional.
 * @return Applied staged state, or stable conversion/capacity failure context.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Positional>
[[nodiscard]] constexpr auto apply_positional(std::span<positional_occurrence const>                      occurrences,
                                              std::span<positional_value_type<Tree, Command, Positional>> append_storage = {})
    -> std::expected<positional_action_state<positional_value_type<Tree, Command, Positional>>, option_action_error> {
  static_assert(coherent_defaults(Tree), "etcli declaration: incoherent default value");

  using value_type                             = positional_value_type<Tree, Command, Positional>;
  auto const&                         declared = Tree.nodes_[Command].positionals_[Positional];
  constexpr auto                      kind     = Tree.nodes_[Command].positionals_[Positional].value_;
  constexpr auto                      variadic = Tree.nodes_[Command].positionals_[Positional].maximum_count_ > 1;
  positional_action_state<value_type> state{};

  std::size_t matched_count            = 0;
  std::size_t first_excess_token_index = 0;
  for (auto const& occurrence : occurrences) {
    if (occurrence.positional_index() != Positional) {
      continue;
    }
    if (matched_count == append_storage.size()) {
      first_excess_token_index = occurrence.token_index();
    }
    ++matched_count;
  }

  if constexpr (variadic) {
    if (matched_count > append_storage.size()) {
      return std::unexpected(option_action_error{
          .category_           = option_action_error_category::capacity_exceeded,
          .token_index_        = first_excess_token_index,
          .command_index_      = Command,
          .positional_index_   = Positional,
          .matched_count_      = matched_count,
          .required_capacity_  = matched_count,
          .available_capacity_ = append_storage.size(),
      });
    }
  }

  for (auto const& occurrence : occurrences) {
    if (occurrence.positional_index() != Positional) {
      continue;
    }
    state.present_ = true;
    auto converted = detail::convert_positional_token<Tree, Command, Positional>(occurrence.value());
    if (!converted) {
      return std::unexpected(option_action_error{
          .category_           = option_action_error_category::conversion_failed,
          .conversion_         = converted.error(),
          .token_index_        = occurrence.token_index(),
          .command_index_      = Command,
          .positional_index_   = Positional,
          .matched_count_      = matched_count,
          .written_count_      = variadic ? state.count_ : 0,
          .required_capacity_  = variadic ? matched_count : 0,
          .available_capacity_ = variadic ? append_storage.size() : 0,
      });
    }
    if constexpr (variadic) {
      append_storage[state.count_] = *converted;
    } else {
      state.value_ = *converted;
    }
    ++state.count_;
  }

  if constexpr (variadic) {
    state.values_ = append_storage.first(state.count_);
  } else {
    if (matched_count == 0 && !declared.default_value_.empty()) {
      auto converted = detail::convert_value<kind>(declared.default_value_.view(), declared.completion_);
      if (!converted) {
        return std::unexpected(option_action_error{
            .category_         = option_action_error_category::conversion_failed,
            .conversion_       = converted.error(),
            .command_index_    = Command,
            .positional_index_ = Positional,
        });
      }
      state.value_ = *converted;
    }
  }
  return state;
}

namespace detail {

// One option's field of a command_result. A repeated field is a span over its
// array of the caller's storage; a count is the occurrence count widened.
template <auto const& Tree, std::size_t Command, std::size_t Index, typename Result, typename Storage>
constexpr auto fill_option_field(Result& result, Storage& storage, std::span<option_occurrence const> occurrences)
    -> std::expected<void, option_action_error> {
  constexpr auto action = effective_action(Tree.nodes_[Command].options_[Index]);
  if constexpr (action == option_action::append) {
    auto applied = apply_option_action<Tree, Command, Index>(
        occurrences, std::span<option_value_type<Tree, Command, Index>>{std::get<Index>(storage.options_)});
    if (!applied) {
      return std::unexpected(applied.error());
    }
    std::get<Index>(result) = applied->values_;
  } else {
    auto applied = apply_option_action<Tree, Command, Index>(occurrences);
    if (!applied) {
      return std::unexpected(applied.error());
    }
    if constexpr (action == option_action::count) {
      std::get<Index>(result) = static_cast<std::uint64_t>(applied->count());
    } else {
      std::get<Index>(result) = applied->value_;
    }
  }
  return {};
}

// One positional's field, stored after the command's options in the tuple.
template <auto const& Tree, std::size_t Command, std::size_t Index, typename Result, typename Storage>
constexpr auto fill_positional_field(Result& result, Storage& storage, std::span<positional_occurrence const> occurrences)
    -> std::expected<void, option_action_error> {
  constexpr auto field = Tree.nodes_[Command].option_count_ + Index;
  if constexpr (Tree.nodes_[Command].positionals_[Index].maximum_count_ > 1) {
    auto applied = apply_positional<Tree, Command, Index>(
        occurrences, std::span<positional_value_type<Tree, Command, Index>>{std::get<Index>(storage.positionals_)});
    if (!applied) {
      return std::unexpected(applied.error());
    }
    std::get<field>(result) = applied->values_;
  } else {
    auto applied = apply_positional<Tree, Command, Index>(occurrences);
    if (!applied) {
      return std::unexpected(applied.error());
    }
    std::get<field>(result) = applied->value_;
  }
  return {};
}

} // namespace detail

/**
 * @brief Build one command's typed result from a finished parse.
 *
 * Each option's field is its action applied to its recorded occurrences
 * (`apply_option_action`) and each positional's field is its positional
 * action applied to its recorded tokens (`apply_positional`), so defaults and
 * conversions hold. @p Command is the selected command or one of
 * its ancestors: an ancestor's options are the options the selected command
 * inherits, and its positionals are absent, because positionals are never
 * inherited. The first failure, options before positionals in declaration order,
 * is returned as an action error. The parse must not have failed: a failed
 * parse recorded only part of its input.
 *
 * Fields of repeated options and variadic positionals are spans over @p storage,
 * which must outlive the result, as the input must for text fields. The call
 * allocates nothing and is `constexpr`, so a whole result can be built under
 * `static_assert`.
 *
 * @tparam Tree Canonical structural declaration passed by reference: a constant with static storage.
 * @tparam Command Pre-order index of the selected command or one of its ancestors.
 * @param state A parse of @p Tree that did not fail.
 * @param storage Caller-owned storage for the repeated fields.
 * @return The command's result, or the first action failure.
 */
export template <auto const& Tree, std::size_t Command, std::size_t Capacity, std::size_t MaxDepth,
                 std::size_t MaxOptionOccurrences, std::size_t MaxPositionalOccurrences, std::size_t AppendCapacity>
[[nodiscard]] constexpr auto
result_from(parse_state<Capacity, MaxDepth, MaxOptionOccurrences, MaxPositionalOccurrences> const& state,
            result_storage<Tree, Command, AppendCapacity>&                                         storage)
    -> std::expected<command_result<Tree, Command>, option_action_error> {
  command_result<Tree, Command>                result{};
  std::expected<void, option_action_error>     status{};
  auto const                                   option_occurrences = state.options().occurrences();
  std::span<positional_occurrence const> const positional_occurrences =
      state.command_index() == Command ? state.positionals().occurrences() : std::span<positional_occurrence const>{};

  [&]<std::size_t... Options, std::size_t... Positionals>(std::index_sequence<Options...>, std::index_sequence<Positionals...>) {
    (void)((... && (status = detail::fill_option_field<Tree, Command, Options>(result, storage, option_occurrences),
                    status.has_value())) &&
           (... && (status = detail::fill_positional_field<Tree, Command, Positionals>(result, storage, positional_occurrences),
                    status.has_value())));
  }(std::make_index_sequence<Tree.nodes_[Command].option_count_>{},
    std::make_index_sequence<Tree.nodes_[Command].positional_count_>{});

  if (!status) {
    return std::unexpected(status.error());
  }
  return result;
}

} // namespace etcli
