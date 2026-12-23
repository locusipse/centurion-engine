/// @file etcli-derive.cppm
/// @brief `etcli:derive` — turns a described spec type into a declaration.
///
/// This partition is the bridge between the two halves of the library, and the
/// reason the single introspection seam is load-bearing rather than ornamental. On one side
/// is `etcli:introspect`, which knows a caller's *type* as a list of
/// `field_info`. On the other is `etcli:declaration`, which knows *values* —
/// `command_tree`, `option_node`, `positional_node` — and which the parser,
/// validator, and result derivation already consume. Everything downstream of
/// here keeps working on declaration values and never learns that a spec type
/// existed.
///
/// That asymmetry is the whole design. It means:
///
///   * The reflection swap touches `describe` and nothing else. When
///     `fields_of<Spec>()` starts coming from `std::meta::members_of`, this
///     file does not change, and neither does anything below it.
///   * A caller who prefers the explicit value API (`cmd({...})`) keeps it.
///     Derivation is an alternative front door, not a replacement, so nothing
///     that already works has to be rewritten to adopt it.
///   * The derived tree is an ordinary `command_tree` value, so it inherits
///     `valid()`'s consteval validation, the typed-result derivation, and the
///     allocation-free parse path for free — none of which had to learn a new
///     representation.
///
/// The conversion runs entirely in constant evaluation and produces a value
/// usable as a template argument, exactly like a hand-written declaration.

export module etcli:derive;

import :names;
import :declaration;
import :introspect;
import std;

namespace etcli {

namespace detail {

/// @brief Strip the trailing underscore this codebase's members carry.
/// @param identifier The member identifier as written in the spec type.
/// @return The identifier without a single trailing `_`.
///
/// The house convention (and clang-tidy's `PublicMemberSuffix`) spells public
/// data members `verbose_`, and reflection's `identifier_of` will hand back
/// exactly that. A CLI option called `--verbose_` would be nobody's intent, so
/// the suffix is dropped here — once, centrally — rather than being worked
/// around at each call site or pushed onto the caller to spell out.
///
/// Only one trailing underscore is removed, and only when something remains:
/// `_` alone stays `_` and fails the name grammar loudly rather than becoming
/// the empty string quietly.
consteval auto strip_member_suffix(std::string_view identifier) -> std::string_view {
  if (identifier.size() > 1 && identifier.back() == '_') {
    return identifier.substr(0, identifier.size() - 1);
  }
  return identifier;
}

} // namespace detail

/// @brief Build the canonical long option name for a spec field.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @param identifier The field identifier, as `field_info::name_` carries it.
/// @return The `--`-prefixed long name, truncated per the capacity profile.
///
/// Underscores inside the identifier become hyphens: `dry_run_` describes a
/// member spelled the way C++ requires and an option spelled the way a command
/// line expects (`--dry-run`). Without this the derived name would be
/// `--dry_run`, which is legal but not what anyone writing the struct meant.
export template <capacities Caps = default_capacities>
[[nodiscard]] consteval auto option_long_name(std::string_view identifier) -> fixed_string<Caps.max_name_> {
  auto const bare = detail::strip_member_suffix(identifier);

  // Built in a local buffer and copied into the fixed_string, which stores its
  // own characters — nothing here outlives the call.
  std::array<char, Caps.max_name_> buffer{};
  std::size_t                      length = 0;
  auto const                       push   = [&buffer, &length](char character) {
    if (length < Caps.max_name_) {
      buffer.at(length++) = character;
    }
  };

  push('-');
  push('-');
  for (char const character : bare) {
    push(character == '_' ? '-' : character);
  }

  return fixed_string<Caps.max_name_>{std::string_view{buffer.data(), length}};
}

/// @brief Build the display name for a derived positional.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @param identifier The field identifier, as `field_info::name_` carries it.
/// @return The positional's name, truncated per the capacity profile.
///
/// Unlike an option, a positional carries no prefix and keeps its underscores:
/// its name appears in usage text as a metavariable, where `dry_run` reads
/// correctly and `dry-run` would imply a spelling the caller never types.
export template <capacities Caps = default_capacities>
[[nodiscard]] consteval auto positional_name(std::string_view identifier) -> fixed_string<Caps.max_name_> {
  return fixed_string<Caps.max_name_>{detail::strip_member_suffix(identifier)};
}

/// @brief Choose the occurrence action a derived option uses.
/// @param value The field's value category.
/// @return `set_true` for a boolean, `set` for everything else.
///
/// A boolean field is a flag: `--verbose` with no operand, storing true. Every
/// other category takes an operand and replaces the stored value. `append` and
/// `count` are deliberately NOT derivable — both are statements about how
/// repetition should behave, which a field's type cannot answer, so they stay
/// explicit in the declaration API.
[[nodiscard]] consteval auto derived_action(value_kind value) -> option_action {
  return value == value_kind::boolean ? option_action::set_true : option_action::set;
}

/// @brief Derive one option declaration from one field description.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @param field The field description.
/// @return The option declaration the field maps to.
export template <capacities Caps = default_capacities>
[[nodiscard]] consteval auto option_from(field_info const& field) -> option_node<Caps> {
  return option_node<Caps>{
      .long_name_ = option_long_name<Caps>(field.name_),
      .value_     = field.value_,
      .action_    = derived_action(field.value_),
      .required_  = field.required_,
  };
}

/// @brief Derive one positional declaration from one field description.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @param field The field description.
/// @return The positional declaration the field maps to.
export template <capacities Caps = default_capacities>
[[nodiscard]] consteval auto positional_from(field_info const& field) -> positional_node<Caps> {
  return positional_node<Caps>{
      .name_     = positional_name<Caps>(field.name_),
      .value_    = field.value_,
      .required_ = field.required_,
  };
}

/// @brief Collect every option-role field of `Spec` as a declaration set.
/// @tparam Spec A described spec type.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @return The option set, in declaration order.
export template <described Spec, capacities Caps = default_capacities>
[[nodiscard]] consteval auto options_from() -> option_set<Caps> {
  option_set<Caps> result{};
  for (auto const& field : fields_of<Spec>()) {
    if (field.role_ != field_role::option) {
      continue;
    }
    // A hard error, not truncation: silently dropping a declared option would
    // make the CLI reject an argument the caller believes they declared (ADR
    // 0002's never-silently-truncate rule, applied at declaration time).
    if (result.count_ >= Caps.max_options_) {
      throw "etcli derive: too many options for the capacity profile";
    }
    result.items_.at(result.count_++) = option_from<Caps>(field);
  }
  return result;
}

/// @brief Collect every positional-role field of `Spec` as a declaration set.
/// @tparam Spec A described spec type.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @return The positional set, in declaration order.
export template <described Spec, capacities Caps = default_capacities>
[[nodiscard]] consteval auto positionals_from() -> positional_set<Caps> {
  positional_set<Caps> result{};
  for (auto const& field : fields_of<Spec>()) {
    if (field.role_ != field_role::positional) {
      continue;
    }
    if (result.count_ >= Caps.max_positionals_) {
      throw "etcli derive: too many positionals for the capacity profile";
    }
    result.items_.at(result.count_++) = positional_from<Caps>(field);
  }
  return result;
}

/// @brief Derive a whole command declaration from a spec type.
/// @tparam Spec A described spec type.
/// @tparam Caps Capacity profile (defaults to the simple tier).
/// @param name The command's canonical name.
/// @param summary The command's one-line summary.
/// @param subcommands Already-built child subtrees, if any.
/// @return The command and its subtree as one structural value.
///
/// Name, summary, and subcommand structure are arguments rather than derived:
/// none of them is a property of the spec *type*. A struct describes one
/// command's arguments; what that command is called and what it nests are
/// facts about the program, and reflection will not supply them either. Making
/// them parameters keeps the derived path honest about where the boundary is,
/// instead of inventing a name from the type and being wrong in a way the
/// caller has to work around.
///
/// The result is an ordinary `command_tree`. Pass it to `valid()`,
/// `parse<>()`, and `command_result<>` exactly as if it had been hand-written
/// — which, as `derive.t.cpp` asserts, is bit-for-bit what it is.
export template <described Spec, capacities Caps = default_capacities>
[[nodiscard]] consteval auto cmd_from(std::string_view name, std::string_view summary, forest<Caps> subcommands = {})
    -> command_tree<Caps> {
  return cmd<Caps>({
      .name_        = fixed_string<Caps.max_name_>{name},
      .summary_     = fixed_string<Caps.max_text_>{summary},
      .options_     = options_from<Spec, Caps>(),
      .positionals_ = positionals_from<Spec, Caps>(),
      .subcommands_ = subcommands,
  });
}

} // namespace etcli
