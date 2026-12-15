/// @file etcli-generate-common.cppm
/// @brief `etcli.generate:common` — what every generator shares: the options, the
/// compile-time constant `generated<N>`, which commands and options a generator
/// lists, and the small writers the formats are built from.
///
/// Every generator writes into a caller's `text_sink` and is `constexpr`, as
/// `render_help` is (SPEC-GEN-1). A sink that is too small keeps counting, so the
/// same call into an empty span measures the output; `generated<N>` is that
/// measurement turned into a constant. Nothing here allocates.

export module etcli.generate:common;

import etcli;
import std;

namespace etcli {

/// @brief The shells a completion script is written for.
export enum class shell {
  bash, ///< A script for bash, registered with `complete -F`.
  zsh,  ///< A script for zsh, starting with `#compdef`.
  fish  ///< A script for fish, with one `complete` line per candidate.
};

/// @brief Which commands and options a completion script lists (SPEC-GEN-2).
export struct completion_options {
  /// @brief List hidden commands and options too.
  bool include_hidden_{false};
  /// @brief List deprecated commands and options.
  bool include_deprecated_{true};

  /// @brief Compare two option sets field by field.
  /// @return True when every field is equal.
  [[nodiscard]] constexpr auto operator==(completion_options const&) const -> bool = default;
};

/// @brief The completion options a constant form uses when none are named.
export inline constexpr completion_options default_completion_options{};

/// @brief A generator's output as a constant, sized when it is made.
///
/// `constexpr auto page = etcli::man_page<tree, "copy">();` holds the page in
/// exactly as many characters as it has (SPEC-GEN-1). The text is not null
/// terminated.
///
/// @tparam Size The number of characters.
export template <std::size_t Size>
struct generated {
  /// @brief The characters.
  std::array<char, Size> text_{};

  /// @brief The number of characters.
  /// @return `Size`.
  [[nodiscard]] static constexpr auto size() -> std::size_t {
    return Size;
  }

  /// @brief View the characters.
  /// @return A view over the text, valid while this object is.
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {text_.data(), Size};
  }

  /// @brief Convert to a view, so a constant passes where text does.
  /// @return The same view as `view()`.
  [[nodiscard]] constexpr operator std::string_view() const { // NOLINT(google-explicit-constructor)
    return view();
  }

  /// @brief Compare two constants by their characters.
  /// @return True when both hold the same text.
  [[nodiscard]] constexpr auto operator==(generated const&) const -> bool = default;
};

namespace detail {

/// @brief A string literal as a template argument: a command path.
/// @tparam Size The literal's size, terminator included.
template <std::size_t Size>
struct path_literal {
  /// @brief The characters, terminator included.
  char text_[Size]{};

  /// @brief Copy a string literal.
  /// @param literal The literal.
  consteval path_literal(char const (&literal)[Size]) {
    for (std::size_t index = 0; index < Size; ++index) {
      text_[index] = literal[index];
    }
  }

  /// @brief View the characters without the terminator.
  /// @return The path.
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {text_, Size - 1};
  }
};

/// @brief The command a path names, or `npos`.
/// @tparam Tree The declaration tree.
/// @param path The canonical command path without the root, words separated by
///        one space; empty for the root.
/// @return The command's pre-order index.
template <auto Tree>
consteval auto command_for_path(std::string_view path) -> std::size_t {
  std::size_t current = 0;
  if (path.empty()) {
    return current;
  }
  while (true) {
    auto const space = path.find(' ');
    auto const word  = path.substr(0, space);
    if (word.empty()) {
      return npos;
    }
    auto found = npos;
    for (std::size_t index = 0; index < Tree.size(); ++index) {
      if (Tree.nodes_[index].parent_ == current && Tree.nodes_[index].name_.view() == word) {
        found = index;
        break;
      }
    }
    if (found == npos) {
      return npos;
    }
    current = found;
    if (space == std::string_view::npos) {
      return current;
    }
    path = path.substr(space + 1);
    if (path.empty()) {
      return npos;
    }
  }
}

/// @brief What a generator lists: the two switches every options value carries.
struct listing {
  /// @brief Whether hidden declarations are listed.
  bool hidden_{false};
  /// @brief Whether deprecated declarations are listed.
  bool deprecated_{true};
};

/// @brief Whether a declaration with this visibility is listed.
/// @param where The declared visibility.
/// @param what The listing.
/// @return True when the declaration is listed.
constexpr auto is_listed(visibility where, listing what) -> bool {
  switch (where) {
  case visibility::visible:
    return true;
  case visibility::hidden:
    return what.hidden_;
  case visibility::deprecated:
    return what.deprecated_;
  }
  return false;
}

/// @brief Whether a command is listed: it and every ancestor (SPEC-GEN-2).
///
/// A hidden or excluded command takes its whole subtree with it.
///
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param what The listing.
/// @return True when the command and each of its ancestors is listed.
template <capacities Caps>
constexpr auto command_listed(command_tree<Caps> const& tree, std::size_t command, listing what) -> bool {
  if (command >= tree.count_) {
    return false;
  }
  auto steps = std::size_t{0};
  for (auto node = command; node != npos && steps <= Caps.max_nodes_; node = tree.nodes_.at(node).parent_) {
    if (tree.nodes_.at(node).parent_ != npos && !is_listed(tree.nodes_.at(node).visibility_, what)) {
      return false;
    }
    ++steps;
  }
  return true;
}

/// @brief Whether a command has a listed child.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the parent.
/// @param what The listing.
/// @return True when some direct child is listed.
template <capacities Caps>
constexpr auto has_listed_child(command_tree<Caps> const& tree, std::size_t command, listing what) -> bool {
  for (std::size_t index = 0; index < tree.count_; ++index) {
    if (tree.nodes_.at(index).parent_ == command && is_listed(tree.nodes_.at(index).visibility_, what)) {
      return true;
    }
  }
  return false;
}

/// @brief The commands from the root to a command, root first.
/// @tparam Caps Capacity profile of the tree.
template <capacities Caps>
struct chain {
  /// @brief The pre-order indices, root first; only the first @ref count_ are valid.
  std::array<std::size_t, Caps.max_nodes_> nodes_{};
  /// @brief How many commands lie on the chain.
  std::size_t count_{};
};

/// @brief Walk from a command up to the root.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @return The chain, root first. Bounded by the node capacity, so a malformed
///         parent link cannot spin.
template <capacities Caps>
constexpr auto chain_to(command_tree<Caps> const& tree, std::size_t command) -> chain<Caps> {
  chain<Caps> result{};
  for (auto node = command; node != npos && node < tree.count_ && result.count_ < Caps.max_nodes_;
       node      = tree.nodes_.at(node).parent_) {
    result.nodes_.at(result.count_++) = node;
  }
  for (std::size_t index = 0; index * 2 + 1 < result.count_; ++index) {
    auto const mirror        = result.count_ - 1 - index;
    auto const carried       = result.nodes_.at(index);
    result.nodes_.at(index)  = result.nodes_.at(mirror);
    result.nodes_.at(mirror) = carried;
  }
  return result;
}

/// @brief Write the names from the root to a command, joined by a separator.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param sink The destination.
/// @param separator What goes between two names.
/// @param with_root Whether the root's name is written.
template <capacities Caps>
constexpr auto write_names(command_tree<Caps> const& tree, std::size_t command, text_sink& sink, std::string_view separator,
                           bool with_root) -> void {
  auto const path  = chain_to(tree, command);
  auto       first = true;
  for (std::size_t index = with_root ? 0 : 1; index < path.count_; ++index) {
    if (!first) {
      sink.write(separator);
    }
    first = false;
    sink.write(tree.nodes_.at(path.nodes_.at(index)).name_.view());
  }
}

/// @brief Write several pieces of text in order.
/// @tparam Parts Types a sink writes: a string view, a string literal or a character.
/// @param sink The destination.
/// @param parts The pieces.
template <typename... Parts>
constexpr auto put(text_sink& sink, Parts const&... parts) -> void {
  (sink.write(parts), ...);
}

/// @brief Call a function for each listed option a command accepts, ancestors first.
/// @tparam Caps Capacity profile of the tree.
/// @tparam Function A callable taking the option and whether it is inherited.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param inherited Whether the options of ancestors are visited.
/// @param what The listing.
/// @param function The callable.
template <capacities Caps, typename Function>
constexpr auto for_each_option(command_tree<Caps> const& tree, std::size_t command, bool inherited, listing what,
                               Function&& function) -> void {
  auto const path = chain_to(tree, command);
  for (std::size_t index = 0; index < path.count_; ++index) {
    auto const  owner = path.nodes_.at(index);
    auto const  own   = owner == command;
    auto const& node  = tree.nodes_.at(owner);
    if (!own && !inherited) {
      continue;
    }
    for (std::size_t position = 0; position < node.option_count_; ++position) {
      if (is_listed(node.options_.at(position).visibility_, what)) {
        function(node.options_.at(position), !own);
      }
    }
  }
}

/// @brief Whether an option takes a value as the next word.
/// @tparam Caps Capacity profile of the option.
/// @param option The option.
/// @return True for the `set` and `append` actions; a flag, a counter and a
///         negation take none.
template <capacities Caps>
constexpr auto takes_value(option_node<Caps> const& option) -> bool {
  auto const action = effective_action(option);
  return action == option_action::set || action == option_action::append;
}

/// @brief The completion an option offers: what it declares, a path option's files.
/// @tparam Caps Capacity profile of the option.
/// @param option The option.
/// @return The declared completion kind, or `files` for a path option that
///         declares none (SPEC-COMP-3).
template <capacities Caps>
constexpr auto effective_kind(option_node<Caps> const& option) -> completion_kind {
  if (option.completion_.kind_ == completion_kind::none && option.value_ == value_kind::path) {
    return completion_kind::files;
  }
  return option.completion_.kind_;
}

/// @brief Whether a completion kind lists words the scripts embed.
/// @param kind The kind.
/// @return True for a choice set and for static candidates.
constexpr auto is_word_list(completion_kind kind) -> bool {
  return kind == completion_kind::choices || kind == completion_kind::static_values;
}

/// @brief Write `a b c`: the candidates of a completion, space separated.
/// @tparam Caps Capacity profile of the completion.
/// @param metadata The completion.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_words(completion<Caps> const& metadata, text_sink& sink) -> void {
  for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
    if (index > 0) {
      sink.write(' ');
    }
    sink.write(metadata.candidates_[index].view());
  }
}

/// @brief The kind names the schema and the man pages use for a value kind.
/// @param kind The value kind.
/// @return `bool`, `int`, `uint`, `float`, `duration`, `string`, `path` or `choice`.
constexpr auto kind_name(value_kind kind) -> std::string_view {
  switch (kind) {
  case value_kind::boolean:
    return "bool";
  case value_kind::signed_integer:
    return "int";
  case value_kind::unsigned_integer:
    return "uint";
  case value_kind::floating:
    return "float";
  case value_kind::duration:
    return "duration";
  case value_kind::text:
    return "string";
  case value_kind::path:
    return "path";
  case value_kind::choice:
    return "choice";
  }
  return {};
}

/// @brief The placeholder a value without a name shows.
/// @param kind The value kind.
/// @return `BOOL`, `N`, `X`, `DURATION`, `VALUE` or `PATH`; empty for a choice,
///         whose candidates stand in for it.
constexpr auto kind_placeholder(value_kind kind) -> std::string_view {
  switch (kind) {
  case value_kind::boolean:
    return "BOOL";
  case value_kind::signed_integer:
  case value_kind::unsigned_integer:
    return "N";
  case value_kind::floating:
    return "X";
  case value_kind::duration:
    return "DURATION";
  case value_kind::text:
    return "VALUE";
  case value_kind::path:
    return "PATH";
  case value_kind::choice:
    return {};
  }
  return {};
}

/// @brief Write a duration in the largest unit that divides it: `10m`, `1500ms`.
/// @param nanoseconds The duration.
/// @param sink The destination.
constexpr auto write_duration(std::uint64_t nanoseconds, text_sink& sink) -> void {
  struct unit {
    std::string_view name_;
    std::uint64_t    nanoseconds_;
  };
  constexpr std::array<unit, 6> units{{{"h", 3'600'000'000'000ULL},
                                       {"m", 60'000'000'000ULL},
                                       {"s", 1'000'000'000ULL},
                                       {"ms", 1'000'000ULL},
                                       {"us", 1'000ULL},
                                       {"ns", 1ULL}}};
  auto const                    write_number = [&sink](std::uint64_t number) {
    std::array<char, 20> digits{};
    auto                 used = std::size_t{0};
    do {
      digits.at(used++) = static_cast<char>('0' + number % 10);
      number /= 10;
    } while (number != 0);
    while (used > 0) {
      sink.write(digits.at(--used));
    }
  };
  if (nanoseconds == 0) {
    sink.write("0s");
    return;
  }
  for (auto const& candidate : units) {
    if (nanoseconds % candidate.nanoseconds_ == 0) {
      write_number(nanoseconds / candidate.nanoseconds_);
      sink.write(candidate.name_);
      return;
    }
  }
}

/// @brief Write an unsigned number in decimal.
/// @param number The number.
/// @param sink The destination.
constexpr auto write_unsigned(std::uint64_t number, text_sink& sink) -> void {
  std::array<char, 20> digits{};
  auto                 used = std::size_t{0};
  do {
    digits.at(used++) = static_cast<char>('0' + number % 10);
    number /= 10;
  } while (number != 0);
  while (used > 0) {
    sink.write(digits.at(--used));
  }
}

/// @brief Write a signed number in decimal.
/// @param number The number.
/// @param sink The destination.
constexpr auto write_signed(std::int64_t number, text_sink& sink) -> void {
  if (number < 0) {
    sink.write('-');
    // Negate in the unsigned type, so the most negative value has a magnitude.
    write_unsigned(std::uint64_t{0} - static_cast<std::uint64_t>(number), sink);
    return;
  }
  write_unsigned(static_cast<std::uint64_t>(number), sink);
}

/// @brief Convert a declared duration default to nanoseconds.
///
/// A default is declared as text and checked when the tree is declared, so the
/// text converts; one that does not, or is negative, gives nothing and is written
/// as declared.
///
/// @param text The declared default.
/// @return The nanoseconds, or nothing when the text is not a duration.
constexpr auto duration_of(std::string_view text) -> std::optional<std::uint64_t> {
  auto const converted = convert_duration(text);
  if (!converted || converted->count() < 0) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(converted->count());
}

/// @brief Run a generator once to measure it and once to fill an exactly sized constant.
///
/// The generator is a captureless lambda over the template arguments of its
/// caller, called with a `text_sink`; being a type, it is default constructed
/// inside the constant expression.
///
/// @tparam Generator The closure type of the lambda.
/// @return The output as a `generated<N>`.
template <typename Generator>
consteval auto make_generated() {
  constexpr auto required = [] {
    text_sink measure{std::span<char>{}};
    return Generator{}(measure).required_;
  }();
  generated<required> output{};
  text_sink           sink{std::span<char>{output.text_}};
  static_cast<void>(Generator{}(sink));
  return output;
}

} // namespace detail

} // namespace etcli
