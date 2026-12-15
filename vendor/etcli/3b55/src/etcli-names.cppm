/// @file etcli-names.cppm
/// @brief Store command names and derive canonical paths.
///
/// fixed_string records truncation. Callers of derive_path must account for the capacity of
/// the destination path.

export module etcli:names;

import std;

// ---------------------------------------------------------------------------
// Name and canonical-path model
//
// This partition is the first production declaration primitive. It supplies the
// three pieces every later declaration layer builds on:
//
//   * a fixed-capacity, constant-evaluable string usable as a structural
//     non-type template parameter member (@ref etcli::fixed_string);
//   * the name grammar that decides which command, option, and positional names
//     are well formed; and
//   * the canonical path representation that names a node's location in the
//     flattened, pre-order command tree by walking upward through parent
//     indices.
//
// The shape is fixed by ADR 0005 (accepted): declarations are a hybrid value
// tree authored root-to-leaf and passed as an `auto` non-type template
// parameter, so every stored string lives in a fixed-capacity buffer (never an
// owning `std::string`/`std::string_view` member) and the tree is flattened in
// pre-order with each node recording only its parent index. These types honor
// that model directly. ADR 0002 (stack-only runtime) and ADR 0001
// (modules-only C++26) require that the whole name/path layer be
// compile-time/value-only with no dynamic allocation; capacity exhaustion is
// surfaced as a flagged, structured condition, never a silent truncation.
//
// Q804 (two-tier capacity) is expressed here at the string granularity: the
// simple tier writes `fixed_string<>` and `command_path<>` with the defaulted
// capacity, while the advanced tier supplies an explicit capacity template
// argument (`fixed_string<64>`). The aggregate declaration-tree capacity profile
// that dimensions option/positional/child arrays is a vocabulary concern (a
// later milestone task) and deliberately not defined here; it will thread its
// `max_text` into `fixed_string`.
// ---------------------------------------------------------------------------

namespace etcli {

/**
 * @brief The default character capacity used by the simple-tier name string.
 *
 * The advanced tier overrides it by supplying an explicit capacity template
 * argument to `fixed_string` or `command_path`.
 */
export inline constexpr std::size_t default_name_capacity = 32;

/**
 * @brief A fixed-capacity, constant-evaluable string usable inside a
 *        non-type template parameter value.
 *
 * The buffer is a `std::array<char, Capacity>`; unused trailing bytes stay zero
 * so defaulted equality compares only the logical contents. Construction is
 * `consteval`, so a value can be built only during constant evaluation, which
 * keeps declaration strings out of any runtime storage. A source longer than
 * `Capacity` is copied up to the capacity and records @ref overflow_ rather than
 * aborting; callers (and the name grammar) treat an overflowed value as invalid,
 * so an over-long name surfaces as a rejected declaration rather than a silent
 * truncation.
 *
 * @tparam Capacity Maximum stored length in bytes; must be positive.
 */
export template <std::size_t Capacity = default_name_capacity>
struct fixed_string {
  static_assert(Capacity > 0, "etcli fixed_string capacity must be positive");

  /** @brief Character storage; bytes at and beyond @ref size_ stay zero. */
  std::array<char, Capacity> data_{};
  /** @brief Logical length of the stored contents. */
  std::size_t size_{};
  /** @brief True when the source exceeded `Capacity` and was truncated. */
  bool overflow_{};

  /** @brief Construct an empty string. */
  consteval fixed_string() = default;

  /**
   * @brief Copy a string view into fixed-capacity storage.
   * @param value Source text; a length beyond `Capacity` sets
   *        @ref overflow_ and truncates the stored copy.
   */
  consteval fixed_string(std::string_view value) {
    overflow_               = value.size() > Capacity;
    std::size_t const limit = overflow_ ? Capacity : value.size();
    for (std::size_t index = 0; index < limit; ++index) {
      data_.at(index) = value[index];
    }
    size_ = limit;
  }

  /**
   * @brief Copy a null-terminated string literal into fixed-capacity storage.
   * @param value Source string literal.
   */
  consteval fixed_string(char const* value) : fixed_string(std::string_view{value}) {
  }

  /**
   * @brief Report the compile-time character capacity.
   * @return The value of `Capacity`.
   */
  [[nodiscard]] static constexpr auto capacity() -> std::size_t {
    return Capacity;
  }

  /**
   * @brief Report the logical length of the stored contents.
   * @return The number of stored characters.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return size_;
  }

  /**
   * @brief Report whether the string is empty.
   * @return True when no characters are stored.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return size_ == 0;
  }

  /**
   * @brief Report whether construction truncated an over-long source.
   * @return True when the source exceeded `Capacity`.
   */
  [[nodiscard]] constexpr auto overflowed() const -> bool {
    return overflow_;
  }

  /**
   * @brief View the stored contents without a trailing null.
   * @return An immutable view valid for the lifetime of this value.
   */
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {data_.data(), size_};
  }

  /**
   * @brief Access one stored character.
   * @param index Zero-based position; must be less than @ref size_.
   * @return The character at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> char {
    return data_.at(index);
  }

  /**
   * @brief Compare two same-capacity strings by logical contents.
   * @return True when both hold identical characters.
   */
  constexpr auto operator==(fixed_string const&) const -> bool = default;
};

// ---------------------------------------------------------------------------
// Name grammar
//
// The grammar is expressed as `constexpr` predicates so it is usable both in
// `static_assert`/`consteval` validation and in ordinary runtime inspection of
// an already-built `constexpr` value. Command and positional names share the
// identifier rule but keep distinct entry points so the two can diverge later
// without a call-site change. Embedded NUL and other non-identifier bytes are
// rejected because they are not members of the identifier character set.
// ---------------------------------------------------------------------------

namespace detail {

constexpr auto is_alpha(char character) -> bool {
  return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
}

constexpr auto is_digit(char character) -> bool {
  return character >= '0' && character <= '9';
}

constexpr auto is_body_character(char character) -> bool {
  return is_alpha(character) || is_digit(character) || character == '-' || character == '_';
}

// An identifier is non-empty, begins with an ASCII letter, and continues with
// letters, digits, hyphens, or underscores. This is the shared basis for
// command, positional, and (after the "--" prefix) long-option names.
constexpr auto is_identifier(std::string_view value) -> bool {
  if (value.empty() || !is_alpha(value.front())) {
    return false;
  }
  for (auto const character : value) {
    if (!is_body_character(character)) {
      return false;
    }
  }
  return true;
}

} // namespace detail

/**
 * @brief Decide whether a string is a well-formed command name.
 * @param name Candidate name.
 * @return True when @p name is a non-empty identifier: a leading ASCII letter
 *         followed by letters, digits, hyphens, or underscores.
 */
export constexpr auto is_command_name(std::string_view name) -> bool {
  return detail::is_identifier(name);
}

/**
 * @brief Decide whether a stored name is a well-formed command name.
 * @tparam Capacity Capacity of the stored string.
 * @param name Candidate name.
 * @return True when @p name did not overflow its capacity and its contents form
 *         a valid command name.
 */
export template <std::size_t Capacity>
constexpr auto is_command_name(fixed_string<Capacity> const& name) -> bool {
  return !name.overflow_ && is_command_name(name.view());
}

/**
 * @brief Decide whether a string is a well-formed positional name.
 * @param name Candidate name.
 * @return True when @p name is a non-empty identifier; positional names share
 *         the command-name grammar.
 */
export constexpr auto is_positional_name(std::string_view name) -> bool {
  return detail::is_identifier(name);
}

/**
 * @brief Decide whether a stored name is a well-formed positional name.
 * @tparam Capacity Capacity of the stored string.
 * @param name Candidate name.
 * @return True when @p name did not overflow its capacity and its contents form
 *         a valid positional name.
 */
export template <std::size_t Capacity>
constexpr auto is_positional_name(fixed_string<Capacity> const& name) -> bool {
  return !name.overflow_ && is_positional_name(name.view());
}

/**
 * @brief Decide whether a string is a well-formed long option name.
 * @param name Candidate name.
 * @return True when @p name begins with `--` and the remainder is a valid
 *         identifier, e.g. `--verbose` or `--no-color`.
 */
export constexpr auto is_long_option_name(std::string_view name) -> bool {
  return name.starts_with("--") && detail::is_identifier(name.substr(2));
}

/**
 * @brief Decide whether a stored name is a well-formed long option name.
 * @tparam Capacity Capacity of the stored string.
 * @param name Candidate name.
 * @return True when @p name did not overflow its capacity and its contents form
 *         a valid long option name.
 */
export template <std::size_t Capacity>
constexpr auto is_long_option_name(fixed_string<Capacity> const& name) -> bool {
  return !name.overflow_ && is_long_option_name(name.view());
}

/**
 * @brief Decide whether a character is a well-formed short option name.
 * @param name Candidate short name.
 * @return True when @p name is a single ASCII letter. Absence of a short name is
 *         represented by the declaration vocabulary, not by this grammar.
 */
export constexpr auto is_short_option_name(char name) -> bool {
  return detail::is_alpha(name);
}

/**
 * @brief Decide whether a string is a well-formed completion-provider identity.
 *
 * A dynamic completion names its provider, and the program supplies it in a
 * provider table. To keep that name stable between the declaration, the
 * generated scripts and the table, a provider name shares the identifier
 * grammar: a leading ASCII letter followed by letters, digits, hyphens, or
 * underscores. This predicate is grammar only; it neither resolves nor invokes a
 * provider.
 *
 * @param name Candidate provider identity.
 * @return True when @p name is a non-empty identifier.
 */
export constexpr auto is_completion_provider(std::string_view name) -> bool {
  return detail::is_identifier(name);
}

/**
 * @brief Decide whether a stored name is a well-formed completion-provider
 *        identity.
 * @tparam Capacity Capacity of the stored string.
 * @param name Candidate provider identity.
 * @return True when @p name did not overflow its capacity and its contents form
 *         a valid completion-provider identity.
 */
export template <std::size_t Capacity>
constexpr auto is_completion_provider(fixed_string<Capacity> const& name) -> bool {
  return !name.overflow_ && is_completion_provider(name.view());
}

// ---------------------------------------------------------------------------
// Canonical path representation
//
// The frozen model flattens the command tree in pre-order and records only a
// parent index per node. A node's canonical path is therefore derived by
// walking upward through those parent links to the root and reversing the
// collected names. `path_node` is the minimal pre-order element the path layer
// needs (a name plus a parent link); the richer declaration node type is a
// vocabulary concern of a later milestone task and is intentionally not defined
// here.
// ---------------------------------------------------------------------------

/**
 * @brief Sentinel index meaning "no such node"; the root's parent link.
 */
export inline constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();

/**
 * @brief The default maximum path depth used by the simple-tier path type.
 */
export inline constexpr std::size_t default_path_depth = 8;

/**
 * @brief One element of a flattened, pre-order command layout.
 *
 * The parent link is the only structural relationship the path layer needs:
 * @ref parent_ indexes the enclosing command, or is `npos` for the root.
 *
 * @tparam Capacity Capacity of the stored name.
 */
export template <std::size_t Capacity = default_name_capacity>
struct path_node {
  /** @brief The command's canonical name. */
  fixed_string<Capacity> name_{};
  /** @brief Index of the enclosing command, or `npos` for the root. */
  std::size_t parent_{npos};
};

namespace detail {

// Recovers the character capacity from a `fixed_string`-typed member so the path
// derivations can size their result without a separate template argument.
template <typename T>
struct name_capacity;

template <std::size_t Capacity>
struct name_capacity<fixed_string<Capacity>> {
  static constexpr std::size_t value = Capacity;
};

template <typename T>
inline constexpr bool is_fixed_string = false;

template <std::size_t Capacity>
inline constexpr bool is_fixed_string<fixed_string<Capacity>> = true;

} // namespace detail

/**
 * @brief A node usable in the flattened, pre-order command layout.
 *
 * Any node the path layer navigates needs exactly two members: a
 * `fixed_string` `name_` and a `parent_` index. `path_node` is the minimal
 * such node, while the richer command node of the declaration vocabulary also
 * satisfies this concept, so the derivations below operate on either without a
 * projection step.
 *
 * @tparam Node Candidate pre-order node type.
 */
export template <typename Node>
concept path_navigable = requires(Node const& node) {
  { node.parent_ } -> std::convertible_to<std::size_t>;
} && detail::is_fixed_string<std::remove_cvref_t<decltype(std::declval<Node const&>().name_)>>;

/**
 * @brief The character capacity of a `path_navigable` node's stored name.
 * @tparam Node A `path_navigable` node type.
 */
export template <path_navigable Node>
inline constexpr std::size_t node_name_capacity =
    detail::name_capacity<std::remove_cvref_t<decltype(std::declval<Node const&>().name_)>>::value;

/**
 * @brief A node's canonical path: the ordered command names from the root.
 *
 * Segments are stored root-first. @ref overflow_ records a path deeper than
 * `MaxDepth` so an over-deep tree surfaces as a flagged, invalid path rather
 * than a silently truncated one.
 *
 * @tparam Capacity Capacity of each stored name segment.
 * @tparam MaxDepth Maximum number of segments the path can hold.
 */
export template <std::size_t Capacity = default_name_capacity, std::size_t MaxDepth = default_path_depth>
struct command_path {
  /** @brief Path segments, root first; only the first @ref size_ are valid. */
  std::array<fixed_string<Capacity>, MaxDepth> segments_{};
  /** @brief Number of valid segments. */
  std::size_t size_{};
  /** @brief True when the source path was deeper than `MaxDepth`. */
  bool overflow_{};

  /**
   * @brief Report the maximum number of segments the path can hold.
   * @return The value of `MaxDepth`.
   */
  [[nodiscard]] static constexpr auto max_depth() -> std::size_t {
    return MaxDepth;
  }

  /**
   * @brief Report the number of valid segments.
   * @return The path length in segments.
   */
  [[nodiscard]] constexpr auto size() const -> std::size_t {
    return size_;
  }

  /**
   * @brief Report whether the path has no segments.
   * @return True when the path is empty.
   */
  [[nodiscard]] constexpr auto empty() const -> bool {
    return size_ == 0;
  }

  /**
   * @brief Report whether derivation exceeded `MaxDepth`.
   * @return True when the source path was too deep to represent.
   */
  [[nodiscard]] constexpr auto overflowed() const -> bool {
    return overflow_;
  }

  /**
   * @brief Access one path segment.
   * @param index Zero-based, root-first position; must be less than @ref size_.
   * @return The segment name at @p index.
   */
  [[nodiscard]] constexpr auto operator[](std::size_t index) const -> fixed_string<Capacity> const& {
    return segments_.at(index);
  }

  /**
   * @brief Access the leaf (deepest) segment.
   * @pre The path is not empty.
   * @return The final segment name.
   */
  [[nodiscard]] constexpr auto leaf() const -> fixed_string<Capacity> const& {
    return segments_.at(size_ - 1);
  }

  /**
   * @brief Compare two same-shaped paths by their segments.
   * @return True when both paths hold identical segments.
   */
  constexpr auto operator==(command_path const&) const -> bool = default;
};

/**
 * @brief Compute a node's depth: the number of ancestors above it.
 * @tparam Node A `path_navigable` node type (for example `path_node` or a
 *         declaration command node).
 * @tparam Count Number of nodes in the pre-order layout.
 * @param nodes Flattened, pre-order command layout.
 * @param index Index of the node whose depth is requested.
 * @return Zero for the root, one for its direct children, and so on.
 */
export template <path_navigable Node, std::size_t Count>
consteval auto depth_of(std::array<Node, Count> const& nodes, std::size_t index) -> std::size_t {
  std::size_t depth   = 0;
  std::size_t current = nodes.at(index).parent_;
  while (current != npos) {
    ++depth;
    current = nodes.at(current).parent_;
  }
  return depth;
}

/**
 * @brief Derive a node's canonical, root-first path from a pre-order layout.
 *
 * The derivation walks upward through `path_node`::parent_ links, collecting
 * ancestor indices, then emits their names root-first. A path deeper than
 * @p MaxDepth sets `command_path::overflow_` and yields an empty path rather
 * than a truncated one.
 *
 * The function is `constexpr` (not `consteval`): the same parent-walk serves
 * compile-time declaration derivations and the runtime command selector
 * (`:parser`), which delegates to it for a runtime-selected index, so the two
 * agree segment-for-segment by construction rather than by a parallel
 * reimplementation.
 *
 * @tparam MaxDepth Maximum representable depth (defaults to the simple tier).
 * @tparam Node A `path_navigable` node type (for example `path_node` or a
 *         declaration command node).
 * @tparam Count Number of nodes in the pre-order layout.
 * @param nodes Flattened, pre-order command layout.
 * @param index Index of the node whose path is derived; `npos` yields an
 *        empty path.
 * @return The canonical path as constant-evaluable data.
 */
export template <std::size_t MaxDepth = default_path_depth, path_navigable Node, std::size_t Count>
constexpr auto derive_path(std::array<Node, Count> const& nodes, std::size_t index)
    -> command_path<node_name_capacity<Node>, MaxDepth> {
  command_path<node_name_capacity<Node>, MaxDepth> result{};
  std::array<std::size_t, MaxDepth>                ancestry{};
  std::size_t                                      depth   = 0;
  std::size_t                                      current = index;
  while (current != npos) {
    if (depth >= MaxDepth) {
      result.overflow_ = true;
      return result;
    }
    ancestry.at(depth) = current;
    ++depth;
    current = nodes.at(current).parent_;
  }
  result.size_ = depth;
  for (std::size_t position = 0; position < depth; ++position) {
    result.segments_.at(position) = nodes.at(ancestry.at(depth - 1 - position)).name_;
  }
  return result;
}

} // namespace etcli
