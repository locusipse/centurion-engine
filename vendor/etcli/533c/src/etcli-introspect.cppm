/// @file etcli-introspect.cppm
/// @brief `etcli:introspect` — the single seam through which etcli learns the
/// shape of a caller's spec type (ADR 0003).
///
/// Everything etcli knows about a user's command/option struct enters through
/// this file and nowhere else. That is the whole point: the pinned toolchain
/// (Homebrew LLVM 23, docs/toolchain-parity.md) has no P2996 reflection —
/// `^^T` does not parse and libc++ ships no `<meta>` — so the descriptions
/// below are supplied by an explicit `describe<Spec>` specialization today.
/// When reflection is available, the ONLY file that changes is this one:
/// `describe` gains a default definition derived from
/// `std::meta::members_of(^^Spec, ...)`, existing hand-written
/// specializations keep working as explicit overrides, and no other
/// translation unit in the library or in a consumer is edited.
///
/// The rules that keep that swap a one-file change, and that every other
/// partition must respect:
///
///   1. No parser, validator, renderer, or result type may inspect a spec
///      type directly. They consume `field_info`, never `Spec`.
///   2. Nothing outside this file may name `describe`. Use `fields_of<Spec>()`
///      and friends.
///   3. Descriptions are consumed at compile time only. `std::meta::info` can
///      never exist at runtime, so a runtime dependency on introspection would
///      be exactly the coupling that makes the swap impossible later.
///
/// ADR 0003, the reflection seam, records the decision and its alternatives.

export module etcli:introspect;

import :declaration;
import std;

namespace etcli {

/// @brief Whether a field binds to an option or to a positional argument.
///
/// Under reflection this comes from an annotation on the member, defaulting to
/// `option` — the overwhelmingly common case, and the one that needs no
/// ceremony to express.
export enum class field_role {
  option,    ///< Bound by name (`--verbose`), in any order.
  positional ///< Bound by position, in declaration order.
};

/// @brief Maps a C++ type to the value category etcli parses it as.
/// @tparam Field The spec member's type.
/// @return The matching `value_kind`.
///
/// This is the function reflection will call on `[:type_of(member):]`, which is
/// why it is a type-level mapping rather than a table a caller fills in. A
/// hand-written description uses it the same way (`value_kind_of<bool>()`), so
/// the descriptions written today already agree with what will be derived
/// tomorrow instead of merely resembling it.
///
/// `std::chrono::nanoseconds` maps to `duration`. `choice` and `path` are
/// deliberately unreachable here: a choice set is a declaration concern (a
/// closed candidate list), and a path is text that says what it names, neither
/// a property of the member's type, so each stays an explicit annotation rather
/// than something guessed from the type.
export template <typename Field>
[[nodiscard]] consteval auto value_kind_of() -> value_kind {
  using bare = std::remove_cvref_t<Field>;
  if constexpr (std::same_as<bare, bool>) {
    return value_kind::boolean;
  } else if constexpr (std::same_as<bare, std::string_view>) {
    return value_kind::text;
  } else if constexpr (std::same_as<bare, std::chrono::nanoseconds>) {
    return value_kind::duration;
  } else if constexpr (std::floating_point<bare>) {
    return value_kind::floating;
  } else if constexpr (std::unsigned_integral<bare>) {
    return value_kind::unsigned_integer;
  } else if constexpr (std::signed_integral<bare>) {
    return value_kind::signed_integer;
  } else {
    static_assert(false, "etcli: no value_kind maps to this spec member type");
  }
}

/// @brief Compile-time description of one field on a caller's spec type.
///
/// The vocabulary is deliberately thin — it holds what a CLI needs to bind a
/// token to a destination, and nothing that would be awkward to derive from a
/// reflection later. Every member here has a reflection counterpart:
/// `identifier_of` for the name, the member's position for the index,
/// `value_kind_of<[:type_of(member):]>()` for the value category, and
/// annotations for the role and requiredness. Anything richer (help text,
/// aliases, choice sets, constraint groups) stays in the declaration layer,
/// where it is authored rather than derived.
export struct field_info {
  /// @brief The field's identifier, as written in the spec type.
  ///
  /// Views static storage — a string literal today, and under reflection the
  /// result of `std::meta::identifier_of`, which is likewise static.
  std::string_view name_{};

  /// @brief The field's zero-based declaration order within the spec type.
  ///
  /// Declaration order is the stable identity etcli binds against; it is what
  /// a reflected `members_of` walk yields, so hand-written descriptions must
  /// match the struct's real order.
  std::size_t index_{};

  /// @brief The value category this field parses as.
  ///
  /// Defaults to `boolean` so a flag — the most common field — needs no
  /// spelling out. Anything else should be written as `value_kind_of<T>()`
  /// rather than named directly, so the description cannot disagree with the
  /// member's type.
  value_kind value_{value_kind::boolean};

  /// @brief Whether the field binds by name or by position.
  field_role role_{field_role::option};

  /// @brief Whether the caller must supply this field.
  bool required_{false};

  /// @brief Compare two descriptions field by field.
  /// @param other The description to compare against.
  /// @return True when every described property is identical.
  [[nodiscard]] constexpr auto operator==(field_info const& other) const noexcept -> bool = default;
};

/// @brief The introspection seam: how etcli learns a spec type's fields.
/// @tparam Spec The caller's command/option struct.
///
/// The primary template is declared and left undefined on purpose. A spec
/// type opts in by specializing it with a `static constexpr` range of
/// `field_info` named `fields`, whose storage must outlive every use — a
/// static data member or a namespace-scope constant, never a temporary.
///
/// Under reflection this template acquires a default definition and
/// specializing it becomes optional rather than mandatory. Consumers should
/// therefore not treat "I wrote a specialization" as the contract; they
/// should treat `described<Spec>` as the contract.
export template <typename Spec>
struct describe;

/// @brief Satisfied when `Spec` has a usable description.
/// @tparam Spec The caller's command/option struct.
///
/// This concept — not the presence of a `describe` specialization — is what
/// the rest of the library constrains on, so that the reflection swap widens
/// the set of satisfying types without touching a single constraint.
export template <typename Spec>
concept described = requires {
  { std::span<field_info const>{describe<Spec>::fields} } -> std::same_as<std::span<field_info const>>;
};

/// @brief Yields the compile-time field descriptions for `Spec`.
/// @tparam Spec A described spec type.
/// @return A view over the descriptions, valid for the program's lifetime.
///
/// `consteval` rather than `constexpr` deliberately: introspection results are
/// compile-time inputs to code generation, and forbidding a runtime call is
/// what stops rule 3 above from being violated by accident.
export template <described Spec>
[[nodiscard]] consteval auto fields_of() noexcept -> std::span<field_info const> {
  return std::span<field_info const>{describe<Spec>::fields};
}

/// @brief Counts the described fields on `Spec`.
/// @tparam Spec A described spec type.
/// @return The number of fields.
///
/// This is the number that will replace hand-tuned capacity constants once
/// reflection lands: bounds derived from the spec type are exact, so
/// "capacity exceeded" stops being a reachable outcome for anything the spec
/// itself determines (ADR 0002).
export template <described Spec>
[[nodiscard]] consteval auto field_count() noexcept -> std::size_t {
  return fields_of<Spec>().size();
}

/// @brief Finds a field by name.
/// @tparam Spec A described spec type.
/// @param name The identifier to look for.
/// @return The field's declaration index, or an empty optional if no field
/// carries that name.
export template <described Spec>
[[nodiscard]] consteval auto index_of(std::string_view name) noexcept -> std::optional<std::size_t> {
  for (auto const& field : fields_of<Spec>()) {
    if (field.name_ == name) {
      return field.index_;
    }
  }
  return std::nullopt;
}

/// @brief Reports whether `Spec` declares a field with the given name.
/// @tparam Spec A described spec type.
/// @param name The identifier to look for.
/// @return True when a field carries that name.
export template <described Spec>
[[nodiscard]] consteval auto has_field(std::string_view name) noexcept -> bool {
  return index_of<Spec>(name).has_value();
}

/// @brief Reports whether a description is internally consistent.
/// @tparam Spec A described spec type.
/// @return True when every field has a non-empty name, names are unique, and
/// indices are exactly `0..n-1` in order.
///
/// Hand-written descriptions can disagree with the struct they describe, and
/// a wrong index binds a token to the wrong destination — silently. This is
/// the check that turns that class of mistake into a `static_assert` failure
/// while descriptions are still written by hand. It survives the reflection
/// swap as a cheap invariant on derived descriptions rather than becoming
/// dead code.
export template <described Spec>
[[nodiscard]] consteval auto description_is_well_formed() noexcept -> bool {
  auto const fields = fields_of<Spec>();
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (fields[i].name_.empty() || fields[i].index_ != i) {
      return false;
    }
    for (std::size_t j = i + 1; j < fields.size(); ++j) {
      if (fields[i].name_ == fields[j].name_) {
        return false;
      }
    }
  }
  return true;
}

} // namespace etcli
