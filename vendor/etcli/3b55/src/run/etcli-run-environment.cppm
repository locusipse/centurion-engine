/// @file etcli-run-environment.cppm
/// @brief `etcli.run:environment` — the environment fallback: fill an option the
/// arguments leave out from a variable, before the parse.
///
/// How a value from the environment reaches the parse is a decision with a
/// reason (ADR 0007). The fallback works on the arguments: it inserts
/// `--name value` after the last command word into storage the caller owns, and
/// the parse then reads the result like any other line. Every check therefore
/// applies to the inserted value unchanged (choices, conversion, required options,
/// constraint groups, deprecation warnings), and neither `parse` nor the core
/// ever reads the environment (SPEC-SCOPE-2).
///
/// Running out of storage is an error, never a silent skip: a program that
/// quietly lost a variable's value would behave differently with no diagnostic.
/// A `set_true` option is inserted as one token, `--name=true` or `--name=false`,
/// which the storage has to hold as text, so it carries a small buffer per such
/// option, sized from the tree. Any other value never reaches the parse: it is an
/// `unexpected_option_value` error that carries the whole value from the lookup,
/// so no text is ever shortened.

export module etcli.run:environment;

import etcli;
import :writer;
import std;

namespace etcli {

namespace detail {

/// @brief The character capacity of a tree's stored text.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t environment_text_capacity = std::remove_cvref_t<decltype(Tree.nodes_[0].name_)>::capacity();

/// @brief The longest value a `set_true` option takes: `false`.
inline constexpr std::size_t environment_flag_value_capacity = 5;

/// @brief How many options of a tree name an environment variable.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t environment_option_count = [] {
  std::size_t total = 0;
  for (std::size_t command = 0; command < Tree.size(); ++command) {
    for (std::size_t option = 0; option < Tree.nodes_[command].option_count_; ++option) {
      total += Tree.nodes_[command].options_[option].environment_.empty() ? 0 : 1;
    }
  }
  return total;
}();

/// @brief How many of those options are `set_true` flags, which need a text buffer.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t environment_flag_count = [] {
  std::size_t total = 0;
  for (std::size_t command = 0; command < Tree.size(); ++command) {
    for (std::size_t option = 0; option < Tree.nodes_[command].option_count_; ++option) {
      auto const& declared = Tree.nodes_[command].options_[option];
      total += !declared.environment_.empty() && effective_action(declared) == option_action::set_true ? 1 : 0;
    }
  }
  return total;
}();

/// @brief The longest long name among the `set_true` options that name a variable.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t environment_flag_name_capacity = [] {
  std::size_t longest = 0;
  for (std::size_t command = 0; command < Tree.size(); ++command) {
    for (std::size_t option = 0; option < Tree.nodes_[command].option_count_; ++option) {
      auto const& declared = Tree.nodes_[command].options_[option];
      if (!declared.environment_.empty() && effective_action(declared) == option_action::set_true) {
        longest = std::max(longest, declared.long_name_.view().size());
      }
    }
  }
  return longest;
}();

/// @brief The bytes of one `--name=true` or `--name=false` buffer: the longest name, `=`, and `false`.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t environment_flag_capacity =
    environment_flag_name_capacity<Tree> + 1 + environment_flag_value_capacity;

} // namespace detail

/// @brief How many argument tokens `run` reserves for a tree.
///
/// Sized from the parse's own bounds (SPEC-PARSE-17): every option occurrence is
/// at most two tokens, every positional occurrence one, plus the command words,
/// a `--`, and two tokens for each option that names a variable. A line with
/// more tokens than that is more than `parse` records, so the fallback and the
/// parse agree on what is too many.
/// @tparam Tree The declaration tree.
export template <auto Tree>
inline constexpr std::size_t environment_argument_capacity = 2 * default_max_occurrences + default_max_positional_occurrences +
                                                             Tree.size() + 1 + 2 * detail::environment_option_count<Tree>;

/// @brief The caller's storage for the arguments `with_environment` writes.
///
/// Holds the augmented tokens, `MaxArguments` of them, and a text buffer for each
/// `set_true` option that names a variable. A plain value: declare it where the
/// arguments live and it must outlive the parse that reads them.
///
/// @tparam Tree The declaration tree the storage is for.
/// @tparam MaxArguments How many tokens the augmented arguments may hold.
export template <auto Tree, std::size_t MaxArguments>
struct environment_storage {
  /// @brief The augmented argument tokens; only the first ones `with_environment` reports are valid.
  std::array<std::string_view, MaxArguments> tokens_{};
  /// @brief One `--name=true` or `--name=false` buffer per `set_true` option that names a variable.
  std::array<std::array<char, detail::environment_flag_capacity<Tree>>, detail::environment_flag_count<Tree>> flags_{};
};

namespace detail {

/// @brief Whether a mutual-exclusion or exactly-one group holds an option and
/// another of its members is named by the arguments (SPEC-ENV-5).
/// @tparam Tree The declaration tree.
/// @param scan What the arguments name.
/// @param command The command declaring the option and the groups.
/// @param option The option's index.
template <auto Tree>
constexpr auto partner_named(argument_scan<Tree> const& scan, std::size_t command, std::size_t option) -> bool {
  auto const& node = Tree.nodes_[command];
  for (std::size_t group = 0; group < node.constraint_count_; ++group) {
    auto const& declared = node.constraints_[group];
    if (declared.kind_ == constraint_kind::at_least_one) {
      continue;
    }
    auto holds = false;
    for (std::size_t member = 0; member < declared.members_.size(); ++member) {
      holds = holds || declared.members_[member] == node.options_[option].long_name_;
    }
    if (!holds) {
      continue;
    }
    for (std::size_t member = 0; member < declared.members_.size(); ++member) {
      for (std::size_t other = 0; other < node.option_count_; ++other) {
        if (other != option && node.options_[other].long_name_ == declared.members_[member] && scan.names(command, other)) {
          return true;
        }
      }
    }
  }
  return false;
}

} // namespace detail

/// @brief Fill the options the arguments leave out from the environment.
///
/// Resolves the command the arguments select, as the parse does. Then, for every
/// option of that command and its ancestors (hidden ones included, ancestors
/// first, in declaration order) that names a variable and that the arguments do
/// not name under any spelling, it asks @p lookup. When the variable has a value,
/// the option is inserted just after the last command word: `--name` and the
/// value as two tokens, or `--name=true` or `--name=false` as one for a
/// `set_true` option, which takes exactly those two values: anything else is an
/// `unexpected_option_value` error returned here, for that option, with the whole
/// value from the lookup as its token (`from_environment()` is true). An `append` option receives the whole value as one
/// item. An option is left alone when another member of a mutual-exclusion or
/// exactly-one group that holds it is named by the arguments. When the arguments
/// select a command with subcommands and hold only command words, nothing is
/// inserted (SPEC-ENV-1 to -6).
///
/// The result is the arguments over @p storage, for a program that parses with
/// `parse`. Arguments and insertions that do not fit `MaxArguments` are a
/// `capacity_exceeded` error and nothing is written back; nothing is skipped
/// (SPEC-ENV-7). Neither the arguments nor the values @p lookup returns are
/// copied, except the text `--name=true` or `--name=false` of a `set_true`
/// option, which the storage holds: the views must outlive the parse and the
/// handler (SPEC-ENV-8).
///
/// @tparam Caps The tree's capacity profile.
/// @tparam Tree The declaration tree, the same value as @p tree; it is deduced from @p storage.
/// @tparam MaxArguments How many tokens the storage holds.
/// @param tree The tree.
/// @param arguments The tokens, program name excluded; the program name is kept.
/// @param lookup Gives a variable's value, or nothing when it is unset.
/// @param storage Where the augmented tokens are written.
/// @return The augmented arguments, or the error that says they do not fit.
export template <capacities Caps, auto Tree, std::size_t MaxArguments>
[[nodiscard]] constexpr auto with_environment(command_tree<Caps> const& tree, borrowed_arguments const& arguments,
                                              environment_lookup const& lookup, environment_storage<Tree, MaxArguments>& storage)
    -> std::expected<borrowed_arguments, parse_error> {
  static_assert(std::same_as<command_tree<Caps>, std::remove_cvref_t<decltype(Tree)>>,
                "etcli with_environment: the tree and the storage were declared with different capacity profiles");
  static_cast<void>(tree);

  auto const scan   = scan_arguments<Tree>(arguments);
  auto const insert = scan.group_only_ || scan.command_index_ == npos ? arguments.size() : scan.insertion_index_;

  std::size_t count   = 0;
  auto        failure = [&](std::size_t token_index) {
    return std::unexpected(parse_error{.category_    = parse_error_category::capacity_exceeded,
                                       .token_index_ = token_index,
                                       .token_ = token_index < arguments.size() ? arguments[token_index] : std::string_view{},
                                       .command_index_ = scan.command_index_});
  };
  auto const push = [&](std::string_view token) {
    if (count == MaxArguments) {
      return false;
    }
    storage.tokens_[count++] = token;
    return true;
  };

  // The tokens up to the insertion point.
  for (std::size_t index = 0; index < insert && index < arguments.size(); ++index) {
    if (!push(arguments[index])) {
      return failure(index);
    }
  }

  if (!scan.group_only_ && scan.command_index_ != npos) {
    std::array<std::size_t, Tree.nodes_.size()> chain{};
    std::size_t                                 depth = 0;
    for (auto command = scan.command_index_; command != npos && depth < chain.size(); command = Tree.nodes_[command].parent_) {
      chain[depth++] = command;
    }
    std::size_t flags = 0;
    for (auto position = depth; position-- > 0;) {
      auto const  command = chain[position];
      auto const& node    = Tree.nodes_[command];
      for (std::size_t option = 0; option < node.option_count_; ++option) {
        auto const& declared = node.options_[option];
        if (declared.environment_.empty() || scan.names(command, option) || detail::partner_named<Tree>(scan, command, option)) {
          continue;
        }
        auto const value = lookup ? lookup(declared.environment_.view()) : std::optional<std::string_view>{};
        if (!value) {
          continue;
        }
        if (effective_action(declared) == option_action::set_true) {
          if (*value != "true" && *value != "false") {
            return std::unexpected(parse_error{.category_      = parse_error_category::unexpected_option_value,
                                               .token_index_   = insert,
                                               .token_         = *value,
                                               .command_index_ = command,
                                               .option_index_  = option,
                                               .environment_   = true});
          }
          auto&       text = storage.flags_[flags++];
          std::size_t used = 0;
          for (auto const character : declared.long_name_.view()) {
            text[used++] = character;
          }
          text[used++] = '=';
          for (auto const character : *value) {
            text[used++] = character;
          }
          if (!push(std::string_view{text.data(), used})) {
            return failure(insert);
          }
        } else if (!push(declared.long_name_.view()) || !push(*value)) {
          return failure(insert);
        }
      }
    }
  }

  // The tokens after it.
  for (std::size_t index = insert; index < arguments.size(); ++index) {
    if (!push(arguments[index])) {
      return failure(index);
    }
  }
  return borrowed_arguments::from_arguments(arguments.program_name(),
                                            std::span<std::string_view const>{storage.tokens_.data(), count});
}

} // namespace etcli
