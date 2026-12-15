/// @file etcli-validation.cppm
/// @brief Check command tree invariants at compile time.
///
/// valid combines the declaration checks. Use individual predicates such as valid_names to
/// isolate a rejected declaration.

export module etcli:validation;

import :names;
import :declaration;
import :conversion;
import std;

// ---------------------------------------------------------------------------
// Semantic declaration validation
//
// This partition is the `consteval` validation stage of the constant-evaluation
// pipeline (tech-spec "Constant-evaluation pipeline / Validation"): it accepts a
// declaration tree that is already storage-integral (see @ref etcli::overflowed
// in the `:declaration` partition) and decides whether it is *semantically* well
// formed. Every rule is one `consteval` predicate returning a plain `bool`, and
// @ref etcli::valid is their conjunction. A caller rejects a malformed tree at
// declaration time with a rule-specific marker, for example
// `static_assert(etcli::unique_long_option_names(tree),
//                "etcli declaration: duplicate option name")`.
//
// Splitting one predicate per rule (rather than a single monolithic checker) is
// what lets a compile-fail fixture pin a stable, rule-specific diagnostic marker:
// one rule <-> one predicate <-> one fixture <-> one marker. The predicates reuse
// the `:names` grammar (@ref etcli::is_command_name and friends) unchanged, so
// the grammar has a single definition shared by name/path validation and tree
// validation.
//
// ADR 0002 (stack-only runtime) and ADR 0001 (modules-only C++26) require this
// whole stage to be compile-time and value-only: every predicate is `consteval`,
// every scratch buffer is a fixed-size `std::array` dimensioned by the tree's
// capacity profile, and nothing here allocates.
//
// Rules the specification leaves silent are resolved conservatively and marked
// with a "Conservative:" note on the predicate. Rules that cannot be expressed
// against the current vocabulary (for example the `--no-*` negation opt-in, which
// is a milestone-3 field that does not exist yet) are noted as deferred on the
// nearest related predicate.
// ---------------------------------------------------------------------------

namespace etcli {

namespace detail {

// True when a stored short-option slot is either the "no short name" sentinel or
// a grammatically valid single-letter short name.
constexpr auto short_name_ok(char short_name) -> bool {
  return short_name == no_short_name || is_short_option_name(short_name);
}

// True for the characters a completion candidate may hold so that a shell script
// can carry it unquoted: ASCII letters and digits and `- _ . / @ % + , =`.
constexpr auto is_safe_candidate_character(char character) -> bool {
  return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '-' || character == '_' || character == '.' || character == '/' ||
         character == '@' || character == '%' || character == '+' || character == ',' || character == '=';
}

// Decide whether a completion descriptor is internally consistent for its kind,
// independent of the argument it annotates. `choices`/`static_values` require a
// non-empty, unique, individually non-empty candidate set of shell-safe
// characters and no provider;
// `dynamic` requires a provider and no candidates; the remaining kinds carry
// neither candidates nor a provider.
template <capacities Caps>
consteval auto completion_kind_coherent(completion<Caps> const& metadata) -> bool {
  auto const  has_provider = !metadata.provider_.empty();
  auto const& candidates   = metadata.candidates_;
  if (metadata.kind_ == completion_kind::dynamic) {
    return has_provider && candidates.empty();
  }
  if (metadata.kind_ == completion_kind::choices || metadata.kind_ == completion_kind::static_values) {
    if (candidates.empty() || has_provider) {
      return false;
    }
    for (std::size_t left = 0; left < candidates.size(); ++left) {
      if (candidates[left].empty()) {
        return false;
      }
      for (char const character : candidates[left].view()) {
        if (!is_safe_candidate_character(character)) {
          return false;
        }
      }
      for (std::size_t right = left + 1; right < candidates.size(); ++right) {
        if (candidates[left] == candidates[right]) {
          return false;
        }
      }
    }
    return true;
  }
  // none, files, directories: no static payload of either form.
  return !has_provider && candidates.empty();
}

} // namespace detail

/**
 * @brief Verify every command, option, and positional name against the grammar.
 *
 * Each command name and command alias must satisfy `is_command_name`, each
 * option long name and option alias must satisfy `is_long_option_name`, each
 * present short name must satisfy `is_short_option_name` (the
 * `no_short_name` sentinel is allowed), and each positional name must satisfy
 * `is_positional_name`. An over-long (overflowed) stored name fails the
 * grammar overloads and is therefore rejected here as well.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every stored name is well formed.
 */
export template <capacities Caps>
consteval auto valid_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (!is_command_name(command.name_)) {
      return false;
    }
    for (std::size_t index = 0; index < command.aliases_.size(); ++index) {
      if (!is_command_name(command.aliases_[index])) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!is_long_option_name(option.long_name_) || !detail::short_name_ok(option.short_name_)) {
        return false;
      }
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        if (!is_long_option_name(option.aliases_[alias])) {
          return false;
        }
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      if (!is_positional_name(command.positionals_.at(index).name_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that a command's option long spellings and short names are
 *        unique.
 *
 * Every long spelling (each option's canonical long name together with its
 * aliases) must be distinct within a command, so an alias may not collide with a
 * canonical name, with another alias, or with another option's canonical name.
 * Every present short name must be distinct as well; the `no_short_name`
 * sentinel is exempt because it denotes the absence of a short name.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no command declares a duplicate option long spelling or a
 *         duplicate short name.
 */
export template <capacities Caps>
consteval auto unique_long_option_names(command_tree<Caps> const& tree) -> bool {
  constexpr std::size_t spelling_capacity = Caps.max_options_ * (1 + Caps.max_aliases_);
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const&                                                 command = tree.nodes_.at(node);
    std::array<fixed_string<Caps.max_text_>, spelling_capacity> spellings{};
    std::size_t                                                 spelling_count = 0;
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option             = command.options_.at(index);
      spellings.at(spelling_count++) = option.long_name_;
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        spellings.at(spelling_count++) = option.aliases_[alias];
      }
    }
    for (std::size_t left = 0; left < spelling_count; ++left) {
      for (std::size_t right = left + 1; right < spelling_count; ++right) {
        if (spellings.at(left) == spellings.at(right)) {
          return false;
        }
      }
    }
    for (std::size_t left = 0; left < command.option_count_; ++left) {
      auto const short_left = command.options_.at(left).short_name_;
      if (short_left == no_short_name) {
        continue;
      }
      for (std::size_t right = left + 1; right < command.option_count_; ++right) {
        if (short_left == command.options_.at(right).short_name_) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that visible option spellings do not collide along any
 *        invocation path.
 *
 * Product-spec ("Compile-time validation") requires that visible long and short
 * options not collide along an invocation path, and ADR 0006 fixes that as a
 * declare-once model: an inherited option is declared at a single ancestor and
 * resolved upward, never redeclared or shadowed at a descendant. This predicate
 * walks each command's ancestry through `command_node::parent_` and rejects a
 * command that declares a `visibility::visible` option whose long spelling
 * (canonical name or a long alias) or short name is already declared by a
 * visible option on an ancestor along its path to the root.
 *
 * Scope note: per the product-spec wording the rule governs *visible* options
 * only, so a hidden or deprecated ancestor option does not constrain a
 * descendant's visible spellings, and vice versa. Same-command duplicate
 * spellings are the separate concern of `unique_long_option_names`; this
 * predicate is exclusively cross-level.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no visible option spelling collides across levels along any
 *         root-to-command path.
 */
export template <capacities Caps>
consteval auto unique_path_option_names(command_tree<Caps> const& tree) -> bool {
  auto visible      = [](option_node<Caps> const& option) { return option.visibility_ == visibility::visible; };
  auto long_matches = [](option_node<Caps> const& option, std::string_view spelling) {
    if (option.long_name_.view() == spelling) {
      return true;
    }
    for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
      if (option.aliases_[alias].view() == spelling) {
        return true;
      }
    }
    return false;
  };
  auto generated_matches = [](option_node<Caps> const& option, std::string_view spelling) {
    auto const canonical = option.long_name_.view();
    return option.negatable_ && canonical.starts_with("--") && spelling.starts_with("--no-") &&
           spelling.substr(5) == canonical.substr(2);
  };
  // Whether a visible option on `lower` shares a long spelling or short name with
  // a visible option on `upper` (an ancestor).
  auto collides = [&](command_node<Caps> const& lower, command_node<Caps> const& upper) {
    for (std::size_t low = 0; low < lower.option_count_; ++low) {
      auto const& descendant = lower.options_.at(low);
      if (!visible(descendant)) {
        continue;
      }
      for (std::size_t high = 0; high < upper.option_count_; ++high) {
        auto const& ancestor = upper.options_.at(high);
        if (!visible(ancestor)) {
          continue;
        }
        if (descendant.short_name_ != no_short_name && descendant.short_name_ == ancestor.short_name_) {
          return true;
        }
        if (long_matches(ancestor, descendant.long_name_.view())) {
          return true;
        }
        if (generated_matches(ancestor, descendant.long_name_.view()) ||
            generated_matches(descendant, ancestor.long_name_.view())) {
          return true;
        }
        for (std::size_t alias = 0; alias < descendant.aliases_.size(); ++alias) {
          if (long_matches(ancestor, descendant.aliases_[alias].view()) ||
              generated_matches(ancestor, descendant.aliases_[alias].view())) {
            return true;
          }
        }
        for (std::size_t alias = 0; alias < ancestor.aliases_.size(); ++alias) {
          if (generated_matches(descendant, ancestor.aliases_[alias].view())) {
            return true;
          }
        }
      }
    }
    return false;
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    std::size_t ancestor = tree.nodes_.at(node).parent_;
    while (ancestor != npos) {
      if (collides(tree.nodes_.at(node), tree.nodes_.at(ancestor))) {
        return false;
      }
      ancestor = tree.nodes_.at(ancestor).parent_;
    }
  }
  return true;
}

/**
 * @brief Verify that sibling command names and their aliases do not collide.
 *
 * Among commands that share a parent, every command spelling (each command's
 * canonical name together with its aliases) must be distinct, so a sibling name
 * may not collide with another sibling's name or alias, an alias may not repeat
 * within a command's own list, and an alias may not equal its own command name.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when sibling command spellings are all distinct.
 */
export template <capacities Caps>
consteval auto unique_command_names(command_tree<Caps> const& tree) -> bool {
  auto spellings_of = [](command_node<Caps> const& command) {
    std::array<fixed_string<Caps.max_text_>, 1 + Caps.max_aliases_> spellings{};
    std::size_t                                                     count = 0;
    spellings.at(count++)                                                 = command.name_;
    for (std::size_t index = 0; index < command.aliases_.size(); ++index) {
      spellings.at(count++) = command.aliases_[index];
    }
    return std::pair{spellings, count};
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const [own, own_count] = spellings_of(tree.nodes_.at(node));
    for (std::size_t left = 0; left < own_count; ++left) {
      for (std::size_t right = left + 1; right < own_count; ++right) {
        if (own.at(left) == own.at(right)) {
          return false;
        }
      }
    }
  }
  for (std::size_t left = 0; left < tree.count_; ++left) {
    for (std::size_t right = left + 1; right < tree.count_; ++right) {
      if (tree.nodes_.at(left).parent_ != tree.nodes_.at(right).parent_) {
        continue;
      }
      auto const [left_spellings, left_count]   = spellings_of(tree.nodes_.at(left));
      auto const [right_spellings, right_count] = spellings_of(tree.nodes_.at(right));
      for (std::size_t i = 0; i < left_count; ++i) {
        for (std::size_t j = 0; j < right_count; ++j) {
          if (left_spellings.at(i) == right_spellings.at(j)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that visibility, requiredness and deprecation text agree.
 *
 * Conservative: the specification enumerates `visibility` as exactly one of
 * visible, hidden, or deprecated and does not define a disallowed combination
 * beyond these, so this predicate rejects the representable-but-incoherent
 * cases:
 *
 *  - a `option_node::required_` option that is `visibility::hidden`. A
 *    required option the user must supply cannot also be absent from every
 *    generated surface. Deprecated-and-required is permitted because deprecated
 *    declarations are still shown;
 *  - deprecation text (a replacement or a message) on an option or a command
 *    that is not `visibility::deprecated`, because nothing shows it
 *    (SPEC-TREE-10);
 *  - a root command that is not `visibility::visible`. The root is the
 *    program: a hidden or deprecated root could not be named, listed or warned
 *    about, so the declaration is rejected rather than ignored (SPEC-TREE-9).
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declaration's visibility is coherent.
 */
export template <capacities Caps>
consteval auto coherent_visibility(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (command.parent_ == npos && command.visibility_ != visibility::visible) {
      return false;
    }
    if (command.deprecation_.has_text() && command.visibility_ != visibility::deprecated) {
      return false;
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.required_ && option.visibility_ == visibility::hidden) {
        return false;
      }
      if (option.deprecation_.has_text() && option.visibility_ != visibility::deprecated) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every option's environment fallback is well formed.
 *
 * An `environment_` name, when declared, is an ASCII letter or `_` followed by
 * letters, digits or `_`: the names an environment accepts everywhere. Only an
 * option that takes a value, or a `set_true` flag, can be filled from a
 * variable; a `count` or `set_false` option has nothing the variable could say,
 * so an `environment_` on one is rejected rather than ignored (SPEC-OPT-13,
 * SPEC-VAL-21).
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared environment name is well formed and sits on
 *         an option that can use it.
 */
export template <capacities Caps>
consteval auto coherent_environment(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.environment_.empty()) {
        continue;
      }
      auto const name = option.environment_.view();
      if (!(detail::is_alpha(name.front()) || name.front() == '_')) {
        return false;
      }
      for (auto const character : name) {
        if (!(detail::is_alpha(character) || detail::is_digit(character) || character == '_')) {
          return false;
        }
      }
      auto const action = effective_action(option);
      if (action == option_action::count || action == option_action::set_false) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that positional arguments are ordered unambiguously.
 *
 * Within each command no required positional may follow an optional one, nothing
 * may follow a variadic positional (a `positional_node::maximum_count_`
 * greater than one), which also enforces at most one variadic tail, and every
 * positional must accept at least one occurrence (a `maximum_count_` of zero is
 * degenerate).
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every command's positionals are ordered and bounded.
 */
export template <capacities Caps>
consteval auto ordered_positionals(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command       = tree.nodes_.at(node);
    auto        optional_seen = false;
    auto        variadic_seen = false;
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (positional.maximum_count_ == 0 || variadic_seen || (positional.required_ && optional_seen)) {
        return false;
      }
      optional_seen = optional_seen || !positional.required_;
      variadic_seen = positional.maximum_count_ > 1;
    }
  }
  return true;
}

/**
 * @brief Verify that option actions agree with their value kind.
 *
 * The `option_action::count`, `option_action::set_true`, and
 * `option_action::set_false` actions carry no parsed value, so they require a
 * `value_kind::boolean` option.
 *
 * @note The `append` action stores into bounded repeated result storage whose
 *       capacity is a result-derivation concern (roadmap slug `repeated-defaults`);
 *       the declaration vocabulary has no per-option repetition field yet, so the
 *       "append requires repetition capacity" rule is deferred to that milestone.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every boolean-only action accompanies a boolean value kind.
 */
export template <capacities Caps>
consteval auto coherent_actions(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      auto const  action = effective_action(option);
      auto const  boolean_action =
          action == option_action::count || action == option_action::set_true || action == option_action::set_false;
      if (boolean_action && option.value_ != value_kind::boolean) {
        return false;
      }
      if (option.negatable_) {
        auto const canonical         = option.long_name_.view();
        auto const compatible_action = action == option_action::set || action == option_action::set_true;
        if (option.value_ != value_kind::boolean || !compatible_action || !canonical.starts_with("--") ||
            canonical.size() + 3 > Caps.max_text_) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that declared option and positional defaults are coherent.
 *
 * A default is applied when its argument is absent, so it must be one the
 * argument's own kind converts, and the check runs here so applying it can
 * never fail at run time. A `option_action::count` or
 * `option_action::set_false` option determines its own value and carries no
 * default. A `option_action::set_true` option carries one only when it is
 * negatable and the default is `true`, so `--no-<name>` can turn a flag that is
 * on by default off. A `value_kind::choice` default names a member of its
 * own choice set. A default its own validator rejects is incoherent too: it
 * would be rejected the moment it were typed (SPEC-OPT-15). A positional default
 * belongs to a positional that is neither required nor variadic.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared default is coherent.
 */
export template <capacities Caps>
consteval auto coherent_defaults(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.default_value_.empty()) {
        continue;
      }
      auto const action = effective_action(option);
      if (action == option_action::count || action == option_action::set_false) {
        return false;
      }
      if (action == option_action::set_true && !(option.negatable_ && option.default_value_.view() == "true")) {
        return false;
      }
      if (!detail::converts_as(option.value_, option.default_value_.view(), option.completion_)) {
        return false;
      }
      if (option.validator_ != nullptr && option.validator_(option.default_value_.view()).has_value()) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (positional.default_value_.empty()) {
        continue;
      }
      if (positional.required_ || positional.maximum_count_ > 1) {
        return false;
      }
      if (!detail::converts_as(positional.value_, positional.default_value_.view(), positional.completion_)) {
        return false;
      }
      if (positional.validator_ != nullptr && positional.validator_(positional.default_value_.view()).has_value()) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every constraint group references declared options.
 *
 * Within each command every constraint group must name at least one member, its
 * members must be distinct, and each member must resolve to the canonical long
 * name of an option declared on the same command.
 *
 * Conservative: a mutual-exclusion group with a single member is permitted
 * (trivially satisfiable, not incoherent); the specification does not require a
 * minimum of two members.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every constraint group is non-empty, duplicate-free, and
 *         references only declared options.
 */
export template <capacities Caps>
consteval auto valid_constraints(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t group = 0; group < command.constraint_count_; ++group) {
      auto const& members = command.constraints_.at(group).members_;
      if (members.empty()) {
        return false;
      }
      for (std::size_t left = 0; left < members.size(); ++left) {
        for (std::size_t right = left + 1; right < members.size(); ++right) {
          if (members[left] == members[right]) {
            return false;
          }
        }
        auto resolved = false;
        for (std::size_t index = 0; index < command.option_count_; ++index) {
          if (command.options_.at(index).long_name_ == members[left]) {
            resolved = true;
            break;
          }
        }
        if (!resolved) {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every declared value name is well formed and sits on an
 *        option that shows one.
 *
 * A `value_name_` is what help writes between the angle brackets in place of the
 * kind's placeholder (`<FILE>`, SPEC-OPT-14), so it holds only ASCII letters,
 * digits, `_` and `-`, and only an option that takes a value (`set` or `append`)
 * and is not a `choice` option, whose candidates help writes instead, may have
 * one. The check cannot reject an empty name: an empty `value_name_` is the
 * declaration of no name, which the stored value cannot tell apart.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every declared value name is well formed and on an option
 *         that shows it (SPEC-VAL-22).
 */
export template <capacities Caps>
consteval auto coherent_value_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.value_name_.empty()) {
        continue;
      }
      for (auto const character : option.value_name_.view()) {
        if (!(detail::is_alpha(character) || detail::is_digit(character) || character == '_' || character == '-')) {
          return false;
        }
      }
      auto const action = effective_action(option);
      if ((action != option_action::set && action != option_action::append) || option.value_ == value_kind::choice) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that a validator sits on an argument that takes a value.
 *
 * A validator receives each value the parse reads (SPEC-OPT-15), so an option
 * whose action takes none (`count`, `set_true`, `set_false`) has nothing to
 * validate. A positional always takes a value.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no option without a value declares a validator (SPEC-VAL-23).
 */
export template <capacities Caps>
consteval auto coherent_validators(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.validator_ == nullptr) {
        continue;
      }
      auto const action = effective_action(option);
      if (action != option_action::set && action != option_action::append) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that option and positional completion metadata is coherent.
 *
 * Every completion descriptor must be internally consistent for its kind
 * (`choices`/`static_values` carry a non-empty, unique candidate set, each
 * candidate non-empty and made only of ASCII letters, digits and `- _ . / @ % + , =`
 * so that a completion script can carry it safely, and no provider; `dynamic` carries a provider and no candidates;
 * `none`/`files`/`directories` carry neither). In addition, an argument is a
 * `value_kind::choice` value if and only if its completion is
 * `completion_kind::choices`, so a choice argument must offer its closed
 * candidate set and a non-choice argument may not claim one.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every completion descriptor is coherent with its kind and
 *         its argument's value kind.
 */
export template <capacities Caps>
consteval auto coherent_completion(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (!detail::completion_kind_coherent(option.completion_)) {
        return false;
      }
      if ((option.value_ == value_kind::choice) != (option.completion_.kind_ == completion_kind::choices)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (!detail::completion_kind_coherent(positional.completion_)) {
        return false;
      }
      if ((positional.value_ == value_kind::choice) != (positional.completion_.kind_ == completion_kind::choices)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that every dynamic-completion provider name is
 *        well formed.
 *
 * A dynamic completion names its provider; the program supplies the provider
 * in a provider table and `etcli::complete` calls it when a shell asks for
 * candidates. So that the name stays stable between the declaration, the
 * generated scripts and the table, every `completion_kind::dynamic`
 * descriptor's provider must satisfy the provider-name grammar
 * (`is_completion_provider`). A completion of any other kind carries no
 * provider and is unaffected.
 *
 * This is a distinct rule from `coherent_completion`, which only requires a
 * dynamic descriptor to carry a non-empty provider and no candidates; this
 * predicate additionally constrains the provider's spelling, so a non-empty but
 * malformed provider is rejected here with its own marker.
 *
 * @note Only the name is validated here. That the program's provider table has a
 *       provider of that name is a separate check (`etcli::providers`).
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when every dynamic-provider name is well formed.
 */
export template <capacities Caps>
consteval auto valid_completion_providers(command_tree<Caps> const& tree) -> bool {
  auto provider_ok = [](completion<Caps> const& metadata) {
    return metadata.kind_ != completion_kind::dynamic || is_completion_provider(metadata.provider_);
  };
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      if (!provider_ok(command.options_.at(index).completion_)) {
        return false;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      if (!provider_ok(command.positionals_.at(index).completion_)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * @brief Verify that synthesized names do not collide with declared names.
 *
 * The parser synthesizes a canonical `--no-<name>` negation for options whose
 * declarations opt in with `option_node::negatable_`, and only for those. This
 * predicate reserves that spelling for exactly the negatable options: a boolean
 * option that is not negatable accepts no `--no-<name>`, so a `--no-<name>`
 * declared beside it is an ordinary option and collides with nothing.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no reserved negation collides with a declared option name.
 */
export template <capacities Caps>
consteval auto distinct_generated_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.value_ != value_kind::boolean || !option.negatable_) {
        continue;
      }
      auto const canonical = option.long_name_.view();
      if (!canonical.starts_with("--")) {
        continue;
      }
      auto const core = canonical.substr(2);
      auto collides   = [core](std::string_view spelling) { return spelling.starts_with("--no-") && spelling.substr(5) == core; };
      for (std::size_t other = 0; other < command.option_count_; ++other) {
        auto const& candidate = command.options_.at(other);
        if (collides(candidate.long_name_.view())) {
          return false;
        }
        for (std::size_t alias = 0; alias < candidate.aliases_.size(); ++alias) {
          if (collides(candidate.aliases_[alias].view())) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

/**
 * @brief Verify that no option takes a name the parser reserves for help.
 *
 * The parse recognizes `--help` and `-h` as tokens of their own and ends with a
 * help outcome, so an option declaring the long name `--help` (as its canonical
 * name or an alias) or the short name `h` could never be reached. Rejecting it
 * at declaration time keeps the declaration and the parse saying the same thing.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to inspect.
 * @return True when no option declares `--help` or the short name `h`.
 */
export template <capacities Caps>
consteval auto unreserved_names(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.long_name_.view() == "--help" || option.short_name_ == 'h') {
        return false;
      }
      for (std::size_t alias = 0; alias < option.aliases_.size(); ++alias) {
        if (option.aliases_[alias].view() == "--help") {
          return false;
        }
      }
    }
  }
  return true;
}

/**
 * @brief Validate every semantic invariant of a declaration tree.
 *
 * The conjunction of the storage-integrity query `overflowed` (negated) and
 * every semantic predicate in this partition: names, option-name and
 * command-name uniqueness, cross-level visible-option-spelling uniqueness along
 * each invocation path, visibility and deprecation text, environment fallback,
 * value names, validators, positional ordering, action and default
 * coherence, constraint references, completion coherence, dynamic-provider
 * names, generated-name distinctness, and the reserved help
 * names. A representative
 * declaration asserts this once; a malformed one asserts the specific violated
 * predicate to pin its rule-specific marker.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree Declaration tree to validate.
 * @return True when the tree satisfies every declaration invariant.
 */
export template <capacities Caps>
consteval auto valid(command_tree<Caps> const& tree) -> bool {
  return !overflowed(tree) && valid_names(tree) && unique_long_option_names(tree) && unique_path_option_names(tree) &&
         unique_command_names(tree) && coherent_visibility(tree) && coherent_environment(tree) && coherent_value_names(tree) &&
         coherent_validators(tree) && ordered_positionals(tree) && coherent_actions(tree) && coherent_defaults(tree) &&
         valid_constraints(tree) && coherent_completion(tree) && valid_completion_providers(tree) &&
         distinct_generated_names(tree) && unreserved_names(tree);
}

} // namespace etcli
