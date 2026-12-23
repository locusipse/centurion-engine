/// @file etcli-declaration.cppm
/// @brief Build fixed-capacity command trees at compile time.
///
/// cmd assembles the tree. Check overflowed before relying on its stored names and lists.

export module etcli:declaration;

import :names;
import std;

// ---------------------------------------------------------------------------
// Production declaration vocabulary
//
// This partition is the core of the public declaration API. It models a whole
// command-line interface as one immutable, constant-evaluable *structural*
// value: a command tree authored root-to-leaf, stored in fixed-capacity buffers
// and fixed arrays, and passed into later APIs by reference, as an
// `auto const&` template parameter. By value, the whole tree would be spelled
// out in the symbol name of every function that takes it: gigabytes of names
// for a program of eighty commands. By reference, the name says which tree.
//
// The shape is fixed: the tree is authored as ordinary
// constant-evaluated values (no owning `std::string`/`std::string_view` or
// `std::tuple` members), nodes live in pre-order navigated by a parent index,
// and capacities come in two tiers, a default and an advanced `capacities`.
// Because the runtime allocates nothing and the library is modules-only, the
// whole vocabulary is compile-time/value-only with no dynamic allocation; capacity exhaustion is a
// hard error or a flagged condition, never a silent truncation.
//
// Names reuse the `:names` partition unchanged: every stored string is a
// @ref etcli::fixed_string dimensioned by `capacities::max_name_` (names and
// values) or `capacities::max_text_` (prose), the name
// grammar predicates decide well-formedness, and the pre-order command layout is
// navigated by the generalized @ref etcli::depth_of / @ref etcli::derive_path
// derivations, which accept any @ref etcli::path_navigable node (a command
// node included).
//
// Scope of this partition is the *vocabulary*: the node types, the capacity
// profile, and the authoring helpers. Semantic `consteval` validation (grammar,
// uniqueness, positional ordering, action/type consistency, constraint and
// completion coherence) lives in the sibling `:validation` partition; the
// derived pre-order table remains later work; command-specific typed-result
// derivation lives in the sibling `:result` partition. Storage-capacity integrity
// (node-count, name and prose overflow) is surfaced
// here, because the "never silent truncation" invariant is a property of the
// storage itself rather than of semantic validation: name overflow is reported
// by @ref etcli::name_overflowed, prose overflow by @ref etcli::text_overflowed
// (@ref etcli::overflowed is their union), and total-node overflow is a hard
// error raised by the authoring helpers with a rule-specific marker.
// ---------------------------------------------------------------------------

namespace etcli {

// ---------------------------------------------------------------------------
// Capacity profile (two tiers)
// ---------------------------------------------------------------------------

/**
 * @brief The fixed-capacity storage profile that dimensions a declaration tree.
 *
 * Every field bounds one structural array so the whole tree can live in
 * immutable, constant-evaluated storage with no owning containers. The defaults
 * form the simple-tier profile used when no override is supplied; the advanced
 * tier overrides individual fields with designated initializers (for example
 * `capacities{.max_options_ = 12}`) and threads the result as the leading
 * template argument of every node type and authoring helper.
 */
export struct capacities {
  /**
   * @brief Maximum stored length, in bytes, of a name or a value.
   *
   * Bounds every string that names or selects something: command, option,
   * positional and constraint-group names, aliases, value names, environment
   * variable names, default values, completion providers and candidates,
   * constraint-group members, a deprecation's replacement, and the generated
   * `--no-<name>` of a negatable option.
   */
  std::size_t max_name_ = 32;
  /**
   * @brief Maximum stored length, in bytes, of prose.
   *
   * Bounds a command's summary and description, an option's or positional's
   * description, and a deprecation's message. A long help text costs storage
   * only in these fields, so it does not widen any name.
   */
  std::size_t max_text_ = 32;
  /** @brief Maximum aliases attached to a single command or option. */
  std::size_t max_aliases_ = 4;
  /** @brief Maximum declared completion candidates for one argument. */
  std::size_t max_candidates_ = 8;
  /** @brief Maximum options declared directly on one command. */
  std::size_t max_options_ = 8;
  /** @brief Maximum positionals declared directly on one command. */
  std::size_t max_positionals_ = 4;
  /** @brief Maximum member references in one constraint group. */
  std::size_t max_group_members_ = 8;
  /** @brief Maximum constraint groups declared on one command. */
  std::size_t max_constraints_ = 4;
  /** @brief Maximum direct subcommands of one command. */
  std::size_t max_children_ = 8;
  /** @brief Maximum commands in a single declaration tree. */
  std::size_t max_nodes_ = 32;

  /**
   * @brief Compare two capacity profiles field by field.
   * @return True when every bound is identical.
   */
  constexpr auto operator==(capacities const&) const -> bool = default;
};

/** @brief The simple-tier capacity profile used when no override is supplied. */
export inline constexpr capacities default_capacities{};

/**
 * @brief The sentinel short-option value meaning "this option has no short name".
 */
export inline constexpr char no_short_name = '\0';

// ---------------------------------------------------------------------------
// Scalar metadata enumerations
// ---------------------------------------------------------------------------

/**
 * @brief The scalar category a value-bearing argument converts into.
 *
 * The value policies: booleans, signed and unsigned
 * integers, floating point, durations, borrowed text, paths, and a declared
 * choice set.
 */
export enum class value_kind {
  boolean,          ///< A boolean flag or explicit true/false value.
  signed_integer,   ///< A signed integral value.
  unsigned_integer, ///< An unsigned integral value.
  floating,         ///< A floating-point value.
  duration,         ///< A span of time such as `500ms` or `10m`, kept as `std::chrono::nanoseconds`.
  text,             ///< Borrowed text with no further interpretation.
  path,             ///< Borrowed text naming a file-system path; never checked against the file system.
  choice            ///< A member of a declared, closed candidate set.
};

/**
 * @brief A value validator: a constant function of one value's text.
 *
 * A pointer to a `constexpr` function from the value's text, as the parse reads
 * it and before any conversion, to `std::nullopt` (accept) or a message
 * (reject). The message must outlive the parse; a string literal does. Being a
 * plain function pointer it is a structural value, so a tree that carries
 * validators is still a constant and a template argument, and being constant it
 * keeps the whole parse constant-evaluable. A captureless lambda
 * converts to it; so does the name of a `constexpr` function. A null pointer
 * means no validator.
 */
export using validator = auto (*)(std::string_view) noexcept -> std::optional<std::string_view>;

/**
 * @brief The operation performed when an option occurrence is parsed.
 *
 * The closed initial set fixed by the technical specification: store the value,
 * append to a bounded list, count occurrences, or set a boolean true/false.
 */
export enum class option_action {
  set,       ///< Replace the stored value with the parsed value.
  append,    ///< Append the parsed value to bounded repeated storage.
  count,     ///< Increment a bounded occurrence counter (for example `-vvv`).
  set_true,  ///< Store boolean true on occurrence; also takes `=true` and `=false`.
  set_false, ///< Store boolean false on occurrence.
  /// No action was declared. It means `set_true` for a boolean option and `set`
  /// for every other kind, however the node was built; `effective_action`
  /// gives the action it stands for, and every reader of an action uses that.
  /// `opt` and `options` also store the resolved action.
  automatic
};

/**
 * @brief Whether and how a declaration appears in generated surfaces.
 */
export enum class visibility {
  visible,   ///< Shown in help, completion, and reference output.
  hidden,    ///< Parseable but omitted from generated surfaces.
  deprecated ///< Parseable and shown with a deprecation notice.
};

/**
 * @brief The source used to complete a value-bearing argument.
 *
 * The static sources are declared inline; `dynamic` reserves a named provider
 * name that the program's provider table resolves at run time.
 */
export enum class completion_kind {
  none,          ///< No value completion is offered.
  choices,       ///< The declared closed choice set.
  static_values, ///< A declared list of static candidates.
  files,         ///< File-name hints supplied by the shell.
  directories,   ///< Directory-name hints supplied by the shell.
  dynamic        ///< A named dynamic provider, supplied by the program at run time.
};

/**
 * @brief The relationship a constraint group imposes on its member options.
 */
export enum class constraint_kind {
  mutual_exclusion, ///< At most one member may be present.
  at_least_one,     ///< At least one member must be present.
  exactly_one       ///< Exactly one member must be present.
};

// ---------------------------------------------------------------------------
// Structural collections
// ---------------------------------------------------------------------------

/**
 * @brief A fixed-capacity, structural list of declaration names.
 *
 * Backs alias lists, completion candidate lists, and constraint member lists.
 * Each item is a name or a value, so it is bounded by `capacities::max_name_`.
 * Only the first @ref count_ items are logically present; the remainder stay
 * default-constructed so defaulted equality compares logical contents.
 *
 * @tparam Caps Capacity profile; `max_name_` dimensions each stored string.
 * @tparam Capacity Maximum number of items the list can hold.
 */
export template <capacities Caps, std::size_t Capacity>
struct text_list {
  /** @brief Item storage; only the first @ref count_ entries are valid. */
  std::array<fixed_string<Caps.max_name_>, Capacity> items_{};
  /** @brief Number of valid items. */
  std::size_t count_{};

  /**
   * @brief Report the number of logically stored items.
   * @return The item count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Report whether the list holds no items.
   * @return True when empty.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return count_ == 0;
  }

  /**
   * @brief Access one stored item.
   * @param index Zero-based position; must be less than @ref count_.
   * @return The stored string at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> fixed_string<Caps.max_name_> const& {
    return items_.at(index);
  }

  /**
   * @brief Compare two same-shaped lists by their logical contents.
   * @return True when both hold identical items in order.
   */
  constexpr auto operator==(text_list const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Declaration node values
// ---------------------------------------------------------------------------

/**
 * @brief Completion metadata stored as a structural value.
 *
 * The declaration side of completion: it records the completion source and any
 * static candidates or a dynamic provider's name. The generators in
 * `etcli.generate` and `etcli::complete` in `etcli.run` consume it.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct completion {
  /** @brief The completion source category. */
  completion_kind kind_{completion_kind::none};
  /**
   * @brief Provider name for `completion_kind::dynamic`.
   *
   * Populated only for the dynamic kind and empty otherwise. It names a provider
   * that the program's provider table supplies; well-formedness is a
   * `etcli::valid_completion_providers` concern.
   */
  fixed_string<Caps.max_name_> provider_{};
  /** @brief Static candidates for choice or static-value completion. */
  text_list<Caps, Caps.max_candidates_> candidates_{};

  /**
   * @brief Compare two completion descriptors by their contents.
   * @return True when kind, provider, and candidates match.
   */
  constexpr auto operator==(completion const&) const -> bool = default;
};

/**
 * @brief What a deprecated command or option says about its replacement.
 *
 * Both fields are optional text. Help shows them as
 * `(deprecated[; use <replacement>][; <message>])` and the runner's warning
 * repeats them. Only a declaration whose visibility is
 * `visibility::deprecated` may carry text (`etcli::coherent_visibility`).
 * `etcli::deprecation{.replacement_ = "new"}` is the default-capacity form; a
 * tree with its own capacity profile writes `.deprecation_ = {.replacement_ =
 * "new"}` so the text takes that profile's width.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct deprecation {
  /** @brief What to use instead; empty when none is named. */
  fixed_string<Caps.max_name_> replacement_{};
  /** @brief Why or until when; empty when there is nothing to add. */
  fixed_string<Caps.max_text_> message_{};

  /**
   * @brief Report whether the deprecation carries any text.
   * @return True when a replacement or a message is declared.
   */
  [[nodiscard]] constexpr auto has_text() const -> bool {
    return !replacement_.empty() || !message_.empty();
  }

  /**
   * @brief Compare two deprecations by their text.
   * @return True when replacement and message match.
   */
  constexpr auto operator==(deprecation const&) const -> bool = default;
};

/**
 * @brief A value-oriented option declaration.
 *
 * Authored with designated initializers through `opt`, so a call names each
 * field and every field carries a default. Data members precede the comparison
 * per the project layout convention.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct option_node {
  /** @brief Canonical long option name, including the `--` prefix. */
  fixed_string<Caps.max_name_> long_name_{};
  /** @brief Optional short option name, or `no_short_name` when absent. */
  char short_name_{no_short_name};
  /** @brief Short help description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Scalar value category. */
  value_kind value_{value_kind::boolean};
  /** @brief Occurrence action. */
  option_action action_{option_action::automatic};
  /** @brief Generated-surface visibility. */
  visibility visibility_{visibility::visible};
  /**
   * @brief The replacement and message of a `deprecated` option.
   *
   * Allowed only when @ref visibility_ is `visibility::deprecated`
   * (`etcli::coherent_visibility`). Help and the runner's warning show it.
   */
  deprecation<Caps> deprecation_{};
  /** @brief Whether the option must be supplied. */
  bool required_{false};
  /**
   * @brief Whether the canonical `--no-<name>` spelling is generated.
   *
   * Negation is opt-in and applies only to boolean `set` and `set_true`
   * options. It is derived from the canonical long name, never from aliases.
   */
  bool negatable_{false};
  /** @brief Rendered default value; empty means no declared default. */
  fixed_string<Caps.max_name_> default_value_{};
  /**
   * @brief The environment variable that fills the option when the arguments
   *        leave it out; empty means none.
   *
   * Only `etcli.run`'s `run` and `with_environment` read it.
   * `parse` and `dispatch` never do. It may not be set on a `count` or
   * `set_false` option (`etcli::coherent_environment`).
   */
  fixed_string<Caps.max_name_> environment_{};
  /**
   * @brief The name help shows for the option's value in place of its kind's
   *        placeholder (`<FILE>`); empty means the kind's placeholder.
   *
   * Parsing is unchanged. Only an option that takes a value and is not a
   * `choice` may declare one (`etcli::coherent_value_names`).
   */
  fixed_string<Caps.max_name_> value_name_{};
  /**
   * @brief The validator called on each value of the option as the parse reads
   *        it; null means none.
   *
   * Only an option that takes a value may declare one
   * (`etcli::coherent_validators`).
   */
  validator validator_{nullptr};
  /** @brief Alternate long spellings for the option. */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Value-completion metadata. */
  completion<Caps> completion_{};

  /**
   * @brief Compare two option declarations by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(option_node const&) const -> bool = default;
};

/**
 * @brief The action an option performs, with `option_action::automatic` resolved.
 *
 * An option that names no action is a flag (`set_true`) when its value is
 * `boolean` and takes a value (`set`) otherwise. The rule holds for every node,
 * built through `opt` or by aggregate initialization, so everything that reads an
 * option's action reads it through this function. An explicit action, including
 * `set` on a boolean option, is returned as declared.
 *
 * @tparam Caps Capacity profile of the option.
 * @param option The option to read.
 * @return The declared action, or the one its value kind implies.
 */
export template <capacities Caps>
[[nodiscard]] constexpr auto effective_action(option_node<Caps> const& option) -> option_action {
  if (option.action_ != option_action::automatic) {
    return option.action_;
  }
  return option.value_ == value_kind::boolean ? option_action::set_true : option_action::set;
}

/**
 * @brief A value-oriented positional declaration.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct positional_node {
  /** @brief Positional display name. */
  fixed_string<Caps.max_name_> name_{};
  /** @brief Short help description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Scalar value category. */
  value_kind value_{value_kind::text};
  /** @brief Whether at least one value is required. */
  bool required_{true};
  /** @brief Maximum accepted occurrences; greater than one is repeated. */
  std::size_t maximum_count_{1};
  /**
   * @brief Rendered default value; empty means no declared default.
   *
   * Only an optional, non-variadic positional may declare one. It is converted
   * by @ref value_ when no token fills the positional.
   */
  fixed_string<Caps.max_name_> default_value_{};
  /**
   * @brief The validator called on each token the positional takes as the parse
   *        reads it; null means none.
   */
  validator validator_{nullptr};
  /** @brief Value-completion metadata. */
  completion<Caps> completion_{};

  /**
   * @brief Compare two positional declarations by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(positional_node const&) const -> bool = default;
};

/**
 * @brief A constraint-group declaration stored as data.
 *
 * Records the relationship and the member options it references by long name.
 * `valid_constraints` checks the group is well-formed at declaration time, and
 * `parse` enforces it against a finished parse, reporting
 * `parse_error_category::constraint_violated`.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct constraint_node {
  /** @brief The relationship imposed on the member options. */
  constraint_kind kind_{constraint_kind::mutual_exclusion};
  /** @brief Optional group name for diagnostics and reference output. */
  fixed_string<Caps.max_name_> name_{};
  /** @brief Long names of the options the constraint governs. */
  text_list<Caps, Caps.max_group_members_> members_{};

  /**
   * @brief Compare two constraint declarations by their contents.
   * @return True when kind, name, and members match.
   */
  constexpr auto operator==(constraint_node const&) const -> bool = default;
};

/**
 * @brief A command declaration node in a flattened, pre-order tree.
 *
 * Options, positionals, and constraints are stored inline as fixed arrays plus
 * counts. The parent relationship is the only structural link: @ref parent_
 * indexes the enclosing command, or is `npos` for the root. Because a node's
 * subtree is not a contiguous span in a multi-level pre-order layout, no child
 * range is stored; derivations navigate upward through @ref parent_. The node
 * therefore satisfies @ref path_navigable and can be handed directly to
 * `depth_of` and `derive_path`.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_node {
  /** @brief Canonical command name. */
  fixed_string<Caps.max_name_> name_{};
  /** @brief Short one-line summary. */
  fixed_string<Caps.max_text_> summary_{};
  /** @brief Optional longer description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Alternate command spellings. */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Generated-surface visibility; the root is always `visible`. */
  visibility visibility_{visibility::visible};
  /** @brief The replacement and message of a `deprecated` command. */
  deprecation<Caps> deprecation_{};
  /** @brief Local option storage; only the first @ref option_count_ are valid. */
  std::array<option_node<Caps>, Caps.max_options_> options_{};
  /** @brief Number of valid local options. */
  std::size_t option_count_{};
  /** @brief Local positional storage; only the first @ref positional_count_ are valid. */
  std::array<positional_node<Caps>, Caps.max_positionals_> positionals_{};
  /** @brief Number of valid local positionals. */
  std::size_t positional_count_{};
  /** @brief Constraint storage; only the first @ref constraint_count_ are valid. */
  std::array<constraint_node<Caps>, Caps.max_constraints_> constraints_{};
  /** @brief Number of valid constraints. */
  std::size_t constraint_count_{};
  /** @brief Index of the enclosing command, or `npos` for the root. */
  std::size_t parent_{npos};

  /**
   * @brief Compare two command nodes by their contents.
   * @return True when every field matches.
   */
  constexpr auto operator==(command_node const&) const -> bool = default;
};

/**
 * @brief A whole declaration tree as one structural value.
 *
 * Nodes are stored in pre-order (each parent before its subtree, siblings in
 * declaration order) with each node recording only its parent index, so the
 * value is simultaneously the canonical source and the flat traversal table an
 * `auto const&` template parameter navigates.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_tree {
  /** @brief Pre-order node storage; only the first @ref count_ are valid. */
  std::array<command_node<Caps>, Caps.max_nodes_> nodes_{};
  /** @brief Number of valid nodes. */
  std::size_t count_{};

  /**
   * @brief Report the number of commands in the tree.
   * @return The node count.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return count_;
  }

  /**
   * @brief Compare two same-profile trees by their nodes.
   * @return True when both hold identical nodes in order.
   */
  constexpr auto operator==(command_tree const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Authoring collections
// ---------------------------------------------------------------------------

/** @brief A homogeneous, fixed-capacity option collection produced by `options`. */
export template <capacities Caps = default_capacities>
struct option_set {
  /** @brief Collected options; only the first @ref count_ are valid. */
  std::array<option_node<Caps>, Caps.max_options_> items_{};
  /** @brief Number of collected options. */
  std::size_t count_{};
};

/** @brief A homogeneous, fixed-capacity positional collection produced by `positionals`. */
export template <capacities Caps = default_capacities>
struct positional_set {
  /** @brief Collected positionals; only the first @ref count_ are valid. */
  std::array<positional_node<Caps>, Caps.max_positionals_> items_{};
  /** @brief Number of collected positionals. */
  std::size_t count_{};
};

/** @brief A homogeneous, fixed-capacity constraint collection produced by `constraints`. */
export template <capacities Caps = default_capacities>
struct constraint_set {
  /** @brief Collected constraints; only the first @ref count_ are valid. */
  std::array<constraint_node<Caps>, Caps.max_constraints_> items_{};
  /** @brief Number of collected constraints. */
  std::size_t count_{};
};

/**
 * @brief A pre-order forest of already-flattened subcommand subtrees.
 *
 * Threading one forest value (rather than an array of full trees) through the
 * builder keeps the transient authoring footprint close to a single tree.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct forest {
  /** @brief Concatenated child nodes; only the first @ref count_ are valid. */
  std::array<command_node<Caps>, Caps.max_nodes_> nodes_{};
  /** @brief Number of valid nodes. */
  std::size_t count_{};
};

/**
 * @brief The designated-initializer authoring shape for one command.
 *
 * Passed to `cmd`. Every field defaults, so a leaf command is authored as
 * `cmd({.name_ = "run", .summary_ = "Run a target"})` and nested commands add
 * options, positionals, constraints, and a subcommand forest by name.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 */
export template <capacities Caps = default_capacities>
struct command_spec {
  /** @brief Canonical command name. */
  fixed_string<Caps.max_name_> name_{};
  /** @brief Short one-line summary. */
  fixed_string<Caps.max_text_> summary_{};
  /** @brief Optional longer description. */
  fixed_string<Caps.max_text_> description_{};
  /** @brief Command aliases (see `command_aliases`). */
  text_list<Caps, Caps.max_aliases_> aliases_{};
  /** @brief Generated-surface visibility of the command. */
  visibility visibility_{visibility::visible};
  /** @brief The replacement and message of a `deprecated` command. */
  deprecation<Caps> deprecation_{};
  /** @brief Local options (see `options`). */
  option_set<Caps> options_{};
  /** @brief Local positionals (see `positionals`). */
  positional_set<Caps> positionals_{};
  /** @brief Constraint groups (see `constraints`). */
  constraint_set<Caps> constraints_{};
  /** @brief Direct subcommand forest (see `subcommands`). */
  forest<Caps> subcommands_{};
};

// ---------------------------------------------------------------------------
// Alias helpers (role-specific)
//
// Command aliases and option aliases share a stored representation but have
// distinct spellings so the author's intent is explicit at the call site and a
// misplacement reads wrong rather than silently changing meaning. This replaces
// the prototype's single position-dependent `aliases()` helper.
// ---------------------------------------------------------------------------

namespace detail {

template <capacities Caps, std::size_t Capacity, typename... Values>
consteval auto make_text_list(Values... values) -> text_list<Caps, Capacity> {
  static_assert(sizeof...(Values) <= Capacity, "etcli declaration: too many list entries");
  text_list<Caps, Capacity> result{};
  (void)((result.items_.at(result.count_++) = fixed_string<Caps.max_name_>{values}), ...);
  return result;
}

} // namespace detail

/**
 * @brief Build a command's alias list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like alias types.
 * @param values Alternate command spellings.
 * @return A fixed-capacity alias list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto command_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
  static_assert(sizeof...(Values) <= Caps.max_aliases_, "etcli declaration: too many aliases");
  return detail::make_text_list<Caps, Caps.max_aliases_>(values...);
}

/**
 * @brief Build an option's alias list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like alias types.
 * @param values Alternate long spellings.
 * @return A fixed-capacity alias list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto option_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
  static_assert(sizeof...(Values) <= Caps.max_aliases_, "etcli declaration: too many aliases");
  return detail::make_text_list<Caps, Caps.max_aliases_>(values...);
}

/**
 * @brief Build a constraint group's member-reference list.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values String-like long-name types.
 * @param values Member option long names.
 * @return A fixed-capacity member list; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto members(Values... values) -> text_list<Caps, Caps.max_group_members_> {
  static_assert(sizeof...(Values) <= Caps.max_group_members_, "etcli declaration: too many group members");
  return detail::make_text_list<Caps, Caps.max_group_members_>(values...);
}

// ---------------------------------------------------------------------------
// Completion helpers
// ---------------------------------------------------------------------------

/**
 * @brief Completion metadata for an argument that offers no completion.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `none`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto no_completion() -> completion<Caps> {
  return {};
}

/**
 * @brief Completion metadata for a declared closed choice set.
 *
 * Each candidate must be non-empty and hold only ASCII letters, digits and
 * `- _ . / @ % + , =`, because a completion script embeds it in a word the
 * shell expands; any other character fails `etcli::valid`
 * (`coherent_completion`).
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values Candidate string types.
 * @param values Choice candidates.
 * @return A `choices`-kind descriptor; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto choice_completion(Values... values) -> completion<Caps> {
  static_assert(sizeof...(Values) <= Caps.max_candidates_, "etcli declaration: too many candidates");
  return {.kind_       = completion_kind::choices,
          .provider_   = {},
          .candidates_ = detail::make_text_list<Caps, Caps.max_candidates_>(values...)};
}

/**
 * @brief Completion metadata for a declared list of static candidates.
 *
 * Each candidate must be non-empty and hold only ASCII letters, digits and
 * `- _ . / @ % + , =`, because a completion script embeds it in a word the
 * shell expands; any other character fails `etcli::valid`
 * (`coherent_completion`).
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Values Candidate string types.
 * @param values Static candidates.
 * @return A `static_values`-kind descriptor; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Values>
consteval auto static_completion(Values... values) -> completion<Caps> {
  static_assert(sizeof...(Values) <= Caps.max_candidates_, "etcli declaration: too many candidates");
  return {.kind_       = completion_kind::static_values,
          .provider_   = {},
          .candidates_ = detail::make_text_list<Caps, Caps.max_candidates_>(values...)};
}

/**
 * @brief Completion metadata delegated to the shell's file discovery.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `files`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto file_completion() -> completion<Caps> {
  return {.kind_ = completion_kind::files, .provider_ = {}, .candidates_ = {}};
}

/**
 * @brief Completion metadata delegated to the shell's directory discovery.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @return A `directories`-kind descriptor.
 */
export template <capacities Caps = default_capacities>
consteval auto directory_completion() -> completion<Caps> {
  return {.kind_ = completion_kind::directories, .provider_ = {}, .candidates_ = {}};
}

/**
 * @brief Metadata for a dynamic completion provider.
 *
 * The declaration stores the provider's name as data. The program supplies the
 * provider in a provider table (`etcli::providers`), and `etcli::complete`
 * calls it when a shell asks for candidates. The name must be well formed
 * (@ref etcli::is_completion_provider); the `etcli::valid_completion_providers`
 * validator rejects a malformed one at declaration time. This helper performs no
 * I/O and resolves no provider.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param provider Provider name.
 * @return A `dynamic`-kind descriptor naming the provider.
 */
export template <capacities Caps = default_capacities>
consteval auto dynamic_completion(std::string_view provider) -> completion<Caps> {
  return {.kind_ = completion_kind::dynamic, .provider_ = fixed_string<Caps.max_name_>{provider}, .candidates_ = {}};
}

// ---------------------------------------------------------------------------
// Node authoring helpers
//
// `opt`, `pos`, and `constraint` are the sanctioned authoring verbs of the
// hybrid declaration. Each takes its node as a designated-initializer aggregate whose
// fields all carry defaults, so the common case is concise and a transposed
// value_kind/action/visibility cannot be written: every field is named and the
// compiler checks its type. `std::type_identity_t` keeps the capacity profile a
// non-deduced context so the braced initializer targets the profile's node type.
// ---------------------------------------------------------------------------

namespace detail {

// An option that names no action gets the one its kind implies (`effective_action`).
// `opt` and `options` store it so a built tree reads the same as a hand-written
// one that names the action; a node built around them is read the same way.
template <capacities Caps>
consteval auto with_resolved_action(option_node<Caps> node) -> option_node<Caps> {
  node.action_ = effective_action(node);
  return node;
}

// A `path` argument that names no completion is completed with file names.
// `opt`, `pos`, `options` and `positionals` apply it, so a built
// tree reads the same as one that names `file_completion()` itself.
template <capacities Caps>
consteval auto with_resolved_completion(completion<Caps> metadata, value_kind value) -> completion<Caps> {
  if (value == value_kind::path && metadata.kind_ == completion_kind::none) {
    return completion<Caps>{.kind_ = completion_kind::files, .provider_ = {}, .candidates_ = {}};
  }
  return metadata;
}

template <capacities Caps>
consteval auto with_resolved_completion(option_node<Caps> node) -> option_node<Caps> {
  node.completion_ = with_resolved_completion(node.completion_, node.value_);
  return node;
}

template <capacities Caps>
consteval auto with_resolved_completion(positional_node<Caps> node) -> positional_node<Caps> {
  node.completion_ = with_resolved_completion(node.completion_, node.value_);
  return node;
}

} // namespace detail

/**
 * @brief Author one option declaration from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The option fields, named and defaulted.
 * @return The option declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto opt(std::type_identity_t<option_node<Caps>> node) -> option_node<Caps> {
  return detail::with_resolved_completion(detail::with_resolved_action(node));
}

/**
 * @brief Author one positional declaration from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The positional fields, named and defaulted.
 * @return The positional declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto pos(std::type_identity_t<positional_node<Caps>> node) -> positional_node<Caps> {
  return detail::with_resolved_completion(node);
}

/**
 * @brief Author one constraint group from a designated-initializer aggregate.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param node The constraint fields, named and defaulted.
 * @return The constraint declaration value.
 */
export template <capacities Caps = default_capacities>
consteval auto constraint(std::type_identity_t<constraint_node<Caps>> node) -> constraint_node<Caps> {
  return node;
}

/**
 * @brief Collect the options declared directly on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Options Option value types.
 * @param declared_options Option values from `opt`.
 * @return A fixed-capacity option collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Options>
consteval auto options(Options... declared_options) -> option_set<Caps> {
  static_assert(sizeof...(Options) <= Caps.max_options_, "etcli declaration: too many options");
  option_set<Caps> result{};
  (void)((result.items_.at(result.count_++) =
              detail::with_resolved_completion(detail::with_resolved_action<Caps>(declared_options))),
         ...);
  return result;
}

/**
 * @brief Collect the positionals declared directly on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Positionals Positional value types.
 * @param declared_positionals Positional values from `pos`.
 * @return A fixed-capacity positional collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Positionals>
consteval auto positionals(Positionals... declared_positionals) -> positional_set<Caps> {
  static_assert(sizeof...(Positionals) <= Caps.max_positionals_, "etcli declaration: too many positionals");
  positional_set<Caps> result{};
  (void)((result.items_.at(result.count_++) = detail::with_resolved_completion<Caps>(declared_positionals)), ...);
  return result;
}

/**
 * @brief Collect the constraint groups declared on a command.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Constraints Constraint value types.
 * @param declared_constraints Constraint values from `constraint`.
 * @return A fixed-capacity constraint collection; capacity overflow is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Constraints>
consteval auto constraints(Constraints... declared_constraints) -> constraint_set<Caps> {
  static_assert(sizeof...(Constraints) <= Caps.max_constraints_, "etcli declaration: too many constraints");
  constraint_set<Caps> result{};
  (void)((result.items_.at(result.count_++) = declared_constraints), ...);
  return result;
}

namespace detail {

consteval auto offset_index(std::size_t index, std::size_t base) -> std::size_t {
  return index == npos ? npos : index + base;
}

// Reserve the next pre-order node slot, rejecting total-descendant overflow with
// a rule-specific marker. Without this guard the `std::array::at` write below
// would still fail constant evaluation on overflow, but only with the generic
// library "array::at" out-of-range diagnostic; throwing here surfaces the same
// `etcli declaration: ...` marker family as every other capacity gate so the
// "never a silent truncation" invariant reports which limit was exceeded. The
// throw is only ever reached when the tree exceeds `max_nodes_`; a valid tree
// never evaluates it.
//
// Marker robustness caveat (unlike the `static_assert` capacity gates elsewhere
// in this partition): a `throw` in constant evaluation puts the marker text into
// the compiler diagnostic only via Clang's echoed caret source line, not into the
// diagnostic prose itself. It is therefore robust under the checked-in presets
// but would NOT be matched under `-fno-caret-diagnostics`. This is not expressible
// as a `static_assert` here because the flattened node count is a runtime value of
// the `consteval` walk, not a `sizeof...` pack the other gates static_assert on.
// The compile-fail gate `compile_fail_declaration_node_overflow` relies on the
// default caret behavior accordingly.
consteval auto reserve_node_slot(std::size_t count, std::size_t capacity) -> std::size_t {
  if (count >= capacity) {
    throw "etcli declaration: too many nodes";
  }
  return count;
}

template <capacities Caps>
consteval auto append_subtree(forest<Caps>& accumulator, command_tree<Caps> const& child) -> void {
  auto const base = accumulator.count_;
  for (std::size_t index = 0; index < child.count_; ++index) {
    auto node    = child.nodes_.at(index);
    node.parent_ = detail::offset_index(node.parent_, base);
    accumulator.nodes_.at(detail::reserve_node_slot(accumulator.count_++, Caps.max_nodes_)) = node;
  }
}

} // namespace detail

/**
 * @brief Assemble a forest from already-built subcommand trees.
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @tparam Commands Subtree value types (each a `command_tree`).
 * @param children Child subtrees in declaration order.
 * @return A pre-order forest concatenating each child's nodes; overflow of the
 *         direct-child count is a hard error.
 */
export template <capacities Caps = default_capacities, typename... Commands>
consteval auto subcommands(Commands... children) -> forest<Caps> {
  static_assert(sizeof...(Commands) <= Caps.max_children_, "etcli declaration: too many subcommands");
  forest<Caps> result{};
  (detail::append_subtree(result, children), ...);
  return result;
}

/**
 * @brief Author a command and flatten its whole subtree into one value.
 *
 * The root command is emitted first, then each already-flattened child node with
 * its parent index offset into the combined layout, preserving the pre-order,
 * parent-indexed representation the rest of the API navigates.
 *
 * @tparam Caps Capacity profile (defaults to the simple tier).
 * @param spec The command fields, named and defaulted (see `command_spec`).
 * @return The command and its subtree as one structural value.
 */
export template <capacities Caps = default_capacities>
consteval auto cmd(std::type_identity_t<command_spec<Caps>> spec) -> command_tree<Caps> {
  command_tree<Caps> result{};

  command_node<Caps> root{};
  root.name_                                                                    = spec.name_;
  root.summary_                                                                 = spec.summary_;
  root.description_                                                             = spec.description_;
  root.aliases_                                                                 = spec.aliases_;
  root.visibility_                                                              = spec.visibility_;
  root.deprecation_                                                             = spec.deprecation_;
  root.options_                                                                 = spec.options_.items_;
  root.option_count_                                                            = spec.options_.count_;
  root.positionals_                                                             = spec.positionals_.items_;
  root.positional_count_                                                        = spec.positionals_.count_;
  root.constraints_                                                             = spec.constraints_.items_;
  root.constraint_count_                                                        = spec.constraints_.count_;
  root.parent_                                                                  = npos;
  result.nodes_.at(detail::reserve_node_slot(result.count_++, Caps.max_nodes_)) = root;

  for (std::size_t index = 0; index < spec.subcommands_.count_; ++index) {
    auto node                                                                     = spec.subcommands_.nodes_.at(index);
    node.parent_                                                                  = node.parent_ == npos ? 0 : node.parent_ + 1;
    result.nodes_.at(detail::reserve_node_slot(result.count_++, Caps.max_nodes_)) = node;
  }

  return result;
}

// ---------------------------------------------------------------------------
// Per-tree advanced-tier alias
//
// The advanced tier otherwise repeats the explicit `<caps>` argument on every
// nested helper. `declaration_profile` binds the profile once: an author writes
// `using cli = etcli::declaration_profile<my_caps>;` and then `cli::cmd(...)`,
// `cli::options(cli::opt(...))`, `cli::subcommands()`, and so on, with the
// profile threaded through every call and no per-call `<caps>` repetition. Empty
// collections (a leaf command's `cli::positionals()`) still know their profile,
// which plain deduction could not recover.
// ---------------------------------------------------------------------------

/**
 * @brief A per-tree binding of the advanced-tier capacity profile.
 *
 * Every member mirrors a free authoring helper with @p Caps already applied, so
 * an advanced-tier tree is authored without repeating the profile argument.
 *
 * @tparam Caps The explicit capacity profile bound to every member.
 */
export template <capacities Caps>
struct declaration_profile {
  /**
   * @brief Author an option; see `etcli::opt()`.
   * @param node The option fields, named and defaulted.
   * @return The option declaration value.
   */
  static consteval auto opt(std::type_identity_t<option_node<Caps>> node) -> option_node<Caps> {
    return etcli::opt<Caps>(node);
  }

  /**
   * @brief Author a positional; see `etcli::pos()`.
   * @param node The positional fields, named and defaulted.
   * @return The positional declaration value.
   */
  static consteval auto pos(std::type_identity_t<positional_node<Caps>> node) -> positional_node<Caps> {
    return etcli::pos<Caps>(node);
  }

  /**
   * @brief Author a constraint group; see `etcli::constraint()`.
   * @param node The constraint fields, named and defaulted.
   * @return The constraint declaration value.
   */
  static consteval auto constraint(std::type_identity_t<constraint_node<Caps>> node) -> constraint_node<Caps> {
    return etcli::constraint<Caps>(node);
  }

  /**
   * @brief Collect options; see `etcli::options()`.
   * @tparam Options Option value types.
   * @param declared_options Option values.
   * @return A fixed-capacity option collection.
   */
  template <typename... Options>
  static consteval auto options(Options... declared_options) -> option_set<Caps> {
    return etcli::options<Caps>(declared_options...);
  }

  /**
   * @brief Collect positionals; see `etcli::positionals()`.
   * @tparam Positionals Positional value types.
   * @param declared_positionals Positional values.
   * @return A fixed-capacity positional collection.
   */
  template <typename... Positionals>
  static consteval auto positionals(Positionals... declared_positionals) -> positional_set<Caps> {
    return etcli::positionals<Caps>(declared_positionals...);
  }

  /**
   * @brief Collect constraints; see `etcli::constraints()`.
   * @tparam Constraints Constraint value types.
   * @param declared_constraints Constraint values.
   * @return A fixed-capacity constraint collection.
   */
  template <typename... Constraints>
  static consteval auto constraints(Constraints... declared_constraints) -> constraint_set<Caps> {
    return etcli::constraints<Caps>(declared_constraints...);
  }

  /**
   * @brief Assemble a subcommand forest; see `etcli::subcommands()`.
   * @tparam Commands Subtree value types.
   * @param children Child subtrees.
   * @return A pre-order forest of the children.
   */
  template <typename... Commands>
  static consteval auto subcommands(Commands... children) -> forest<Caps> {
    return etcli::subcommands<Caps>(children...);
  }

  /**
   * @brief Build a command alias list; see `etcli::command_aliases()`.
   * @tparam Values Alias string types.
   * @param values Alternate command spellings.
   * @return A fixed-capacity alias list.
   */
  template <typename... Values>
  static consteval auto command_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
    return etcli::command_aliases<Caps>(values...);
  }

  /**
   * @brief Build an option alias list; see `etcli::option_aliases()`.
   * @tparam Values Alias string types.
   * @param values Alternate long spellings.
   * @return A fixed-capacity alias list.
   */
  template <typename... Values>
  static consteval auto option_aliases(Values... values) -> text_list<Caps, Caps.max_aliases_> {
    return etcli::option_aliases<Caps>(values...);
  }

  /**
   * @brief Build a constraint member list; see `etcli::members()`.
   * @tparam Values Long-name string types.
   * @param values Member option long names.
   * @return A fixed-capacity member list.
   */
  template <typename... Values>
  static consteval auto members(Values... values) -> text_list<Caps, Caps.max_group_members_> {
    return etcli::members<Caps>(values...);
  }

  /**
   * @brief No-completion metadata; see `etcli::no_completion()`.
   * @return A `none`-kind descriptor.
   */
  static consteval auto no_completion() -> completion<Caps> {
    return etcli::no_completion<Caps>();
  }

  /**
   * @brief Choice completion metadata; see `etcli::choice_completion()`.
   * @tparam Values Candidate string types.
   * @param values Choice candidates.
   * @return A `choices`-kind descriptor.
   */
  template <typename... Values>
  static consteval auto choice_completion(Values... values) -> completion<Caps> {
    return etcli::choice_completion<Caps>(values...);
  }

  /**
   * @brief Static-candidate completion metadata; see `etcli::static_completion()`.
   * @tparam Values Candidate string types.
   * @param values Static candidates.
   * @return A `static_values`-kind descriptor.
   */
  template <typename... Values>
  static consteval auto static_completion(Values... values) -> completion<Caps> {
    return etcli::static_completion<Caps>(values...);
  }

  /**
   * @brief File completion metadata; see `etcli::file_completion()`.
   * @return A `files`-kind descriptor.
   */
  static consteval auto file_completion() -> completion<Caps> {
    return etcli::file_completion<Caps>();
  }

  /**
   * @brief Directory completion metadata; see `etcli::directory_completion()`.
   * @return A `directories`-kind descriptor.
   */
  static consteval auto directory_completion() -> completion<Caps> {
    return etcli::directory_completion<Caps>();
  }

  /**
   * @brief Dynamic completion metadata; see `etcli::dynamic_completion()`.
   * @param provider Stable provider identity.
   * @return A `dynamic`-kind descriptor naming the provider.
   */
  static consteval auto dynamic_completion(std::string_view provider) -> completion<Caps> {
    return etcli::dynamic_completion<Caps>(provider);
  }

  /**
   * @brief Author a command tree; see `etcli::cmd()`.
   * @param spec The command fields, named and defaulted.
   * @return The command and its subtree as one structural value.
   */
  static consteval auto cmd(std::type_identity_t<command_spec<Caps>> spec) -> command_tree<Caps> {
    return etcli::cmd<Caps>(spec);
  }
};

// ---------------------------------------------------------------------------
// Storage-capacity integrity
//
// Semantic validation (grammar, uniqueness, positional ordering, action/type
// consistency, constraint and completion coherence) is a later milestone. The
// one integrity property the vocabulary owns here is that no stored string was
// silently truncated: a source longer than its bound (`max_name_` for a name,
// `max_text_` for prose) records an overflow flag, and these queries surface it
// so a `static_assert` can reject the tree with a stable marker instead of
// shipping a truncated declaration. Names and prose are separate queries
// because they have separate bounds and separate remedies.
// ---------------------------------------------------------------------------

namespace detail {

template <capacities Caps, std::size_t Capacity>
consteval auto any_overflow(text_list<Caps, Capacity> const& list) -> bool {
  for (std::size_t index = 0; index < list.count_; ++index) {
    if (list.items_.at(index).overflowed()) {
      return true;
    }
  }
  return false;
}

template <capacities Caps>
consteval auto any_overflow(completion<Caps> const& metadata) -> bool {
  return metadata.provider_.overflowed() || detail::any_overflow(metadata.candidates_);
}

} // namespace detail

/**
 * @brief Report whether any name or value in a tree overflowed its `max_name_`.
 *
 * Covers command, option, positional and constraint-group names, aliases, value
 * names, environment variable names, default values, completion providers and
 * candidates, constraint-group members, and a deprecation's replacement. A
 * storage-integrity query, not a semantic validator: it detects the "silent
 * truncation" the invariants forbid. @ref etcli::valid rejects such a tree.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree The declaration tree to inspect.
 * @return True when at least one name or value was truncated.
 */
export template <capacities Caps>
consteval auto name_overflowed(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (command.name_.overflowed() || detail::any_overflow(command.aliases_) || command.deprecation_.replacement_.overflowed()) {
      return true;
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.long_name_.overflowed() || option.default_value_.overflowed() || option.environment_.overflowed() ||
          option.value_name_.overflowed() || option.deprecation_.replacement_.overflowed() ||
          detail::any_overflow(option.aliases_) || detail::any_overflow(option.completion_)) {
        return true;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      auto const& positional = command.positionals_.at(index);
      if (positional.name_.overflowed() || positional.default_value_.overflowed() ||
          detail::any_overflow(positional.completion_)) {
        return true;
      }
    }
    for (std::size_t index = 0; index < command.constraint_count_; ++index) {
      auto const& group = command.constraints_.at(index);
      if (group.name_.overflowed() || detail::any_overflow(group.members_)) {
        return true;
      }
    }
  }
  return false;
}

/**
 * @brief Report whether any prose in a tree overflowed its `max_text_`.
 *
 * Covers a command's summary and description, an option's or positional's
 * description, and a deprecation's message. @ref etcli::valid rejects such a
 * tree.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree The declaration tree to inspect.
 * @return True when at least one prose string was truncated.
 */
export template <capacities Caps>
consteval auto text_overflowed(command_tree<Caps> const& tree) -> bool {
  for (std::size_t node = 0; node < tree.count_; ++node) {
    auto const& command = tree.nodes_.at(node);
    if (command.summary_.overflowed() || command.description_.overflowed() || command.deprecation_.message_.overflowed()) {
      return true;
    }
    for (std::size_t index = 0; index < command.option_count_; ++index) {
      auto const& option = command.options_.at(index);
      if (option.description_.overflowed() || option.deprecation_.message_.overflowed()) {
        return true;
      }
    }
    for (std::size_t index = 0; index < command.positional_count_; ++index) {
      if (command.positionals_.at(index).description_.overflowed()) {
        return true;
      }
    }
  }
  return false;
}

/**
 * @brief Report whether any stored string in a tree overflowed its bound.
 *
 * The union of @ref etcli::name_overflowed (`max_name_`) and
 * @ref etcli::text_overflowed (`max_text_`). A tree that overflows should be
 * rejected at declaration time with `static_assert(!etcli::overflowed(tree),
 * "...")`; the two narrower queries give each failure its own marker.
 *
 * @tparam Caps Capacity profile of the tree.
 * @param tree The declaration tree to inspect.
 * @return True when at least one string was truncated.
 */
export template <capacities Caps>
consteval auto overflowed(command_tree<Caps> const& tree) -> bool {
  return name_overflowed(tree) || text_overflowed(tree);
}

} // namespace etcli
