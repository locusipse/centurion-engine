/// @file etcli-argument-scan.cppm
/// @brief Find the selected command and explicitly named options.
///
/// scan_arguments supplies insertion and presence information for environment defaults. The
/// parser diagnoses invalid input.

export module etcli:argument_scan;

import :names;
import :declaration;
import :input;
import :parser;
import :option_grammar;
import std;

// ---------------------------------------------------------------------------
// What an argument list names, before any value is read
//
// The environment fallback of `etcli.run` (SPEC-ENV-1 to -8) fills an option
// that the arguments leave out. To do that it has to know three things about the
// arguments that the parse only learns as it goes: which command they select,
// where just after the last command word to put an inserted option, and which
// options they already name under any spelling. This partition answers them
// with the readers the parse itself uses (`resolve_command`, the long and short
// option resolvers, the value-taking rule), so the answer cannot drift from what
// `parse` will then see. It reads no environment, writes nothing and allocates
// nothing; the environment is `etcli.run`'s business, and the core never touches
// it (SPEC-SCOPE-2).
//
// An option is *named* when any spelling of it appears before `--`: its long
// name or an alias, with or without `=value`; `--no-<name>`; its short name
// alone, with an attached value, or inside a cluster. The token after a
// value-taking option is that option's value, whatever it looks like, so a value
// such as `--token` never names an option (SPEC-ENV-3). Command words are
// stepped over the way the parse steps over them, so `--name copy` where `copy`
// is a command word reads as `--name` with no value, as the parse reads it.
// ---------------------------------------------------------------------------

namespace etcli {

namespace detail {

// How many option declarations a tree has in all, which sizes the flat table of
// named options.
template <auto Tree>
inline constexpr std::size_t option_slot_count = [] {
  std::size_t total = 0;
  for (std::size_t index = 0; index < Tree.size(); ++index) {
    total += Tree.nodes_[index].option_count_;
  }
  return total;
}();

} // namespace detail

/**
 * @brief What an argument list selects and names, as the environment fallback needs it.
 *
 * Built by `scan_arguments`. It is a small fixed value: the selected command,
 * the token index just after the last command word, whether the arguments only
 * name a command that has subcommands, and one flag per declared option saying whether the
 * arguments name it.
 *
 * @tparam Tree The declaration tree the arguments were scanned against.
 */
export template <auto Tree>
struct argument_scan {
  /** @brief Pre-order index of the command the arguments select, or `npos` for an empty tree. */
  std::size_t command_index_{npos};
  /** @brief The token index just after the last command word; zero when there is none. */
  std::size_t insertion_index_{0};
  /**
   * @brief Whether the arguments only name a command that has subcommands.
   *
   * True when the selected command has subcommands and every token is a command
   * word: `tool` or `tool group`, which show their help and have nothing to
   * configure yet (SPEC-ENV-6).
   */
  bool group_only_{false};
  /** @brief One flag per declared option, in tree order; true when the arguments name it. */
  std::array<bool, detail::option_slot_count<Tree>> named_{};

  /**
   * @brief Whether the arguments name an option under any spelling.
   * @param command_index Pre-order index of the command declaring the option.
   * @param option_index Index of the option within that command's local options.
   * @return True when a spelling of the option appears before `--`.
   */
  [[nodiscard]] constexpr auto names(std::size_t command_index, std::size_t option_index) const -> bool {
    return named_[slot(command_index, option_index)];
  }

  /**
   * @brief The position of an option in the flat table of declarations.
   * @param command_index Pre-order index of the command declaring the option.
   * @param option_index Index of the option within that command's local options.
   * @return The slot: the options of earlier commands, then the option's own index.
   */
  [[nodiscard]] static constexpr auto slot(std::size_t command_index, std::size_t option_index) -> std::size_t {
    std::size_t before = 0;
    for (std::size_t index = 0; index < command_index; ++index) {
      before += Tree.nodes_[index].option_count_;
    }
    return before + option_index;
  }
};

/**
 * @brief Scan an argument list against a tree without parsing it.
 *
 * Resolves the command path as `parse` resolves it, then reads the tokens before
 * `--` once, recording which options they name. A token the selected command and
 * its ancestors do not know names nothing; the parse reports it. The scan never
 * fails and allocates nothing.
 *
 * @tparam Tree The declaration tree value, threaded as a non-type template parameter.
 * @param arguments The borrowed argument tokens.
 * @return The selected command, the insertion point and the named options.
 */
export template <auto Tree>
[[nodiscard]] constexpr auto scan_arguments(borrowed_arguments const& arguments) -> argument_scan<Tree> {
  argument_scan<Tree> result{};
  if (Tree.size() == 0) {
    return result;
  }
  auto const resolved = detail::resolve_command<Tree, detail::selection_path_depth<Tree>>(argument_cursor{arguments});
  auto const selected = resolved.selection_.index();
  auto const words    = resolved.words();

  result.command_index_   = selected;
  result.insertion_index_ = words.empty() ? 0 : words.back() + 1;
  result.group_only_      = resolved.selection_.stop() == selection_stop::exhausted;
  if (result.group_only_) {
    result.group_only_ = false;
    for (std::size_t index = 0; index < Tree.size(); ++index) {
      if (Tree.nodes_[index].parent_ == selected) {
        result.group_only_ = true;
        break;
      }
    }
  }

  auto const mark = [&result](detail::option_match const& match) {
    result.named_[argument_scan<Tree>::slot(match.command_index_, match.option_index_)] = true;
  };

  // Read the tokens with the command words taken out, as the parse's option
  // reader does, so a value-taking option sees the same "next token" it will see.
  std::size_t index = 0;
  std::size_t next  = 0;
  auto const  step  = [&] {
    while (next < words.size() && index == words[next]) {
      ++index;
      ++next;
    }
  };
  step();
  auto const count = arguments.size();
  while (index < count) {
    std::string_view const token = arguments[index];
    if (token == "--") {
      break;
    }
    ++index;
    step();
    if (!detail::is_option_token(token)) {
      continue;
    }
    if (token.starts_with("--")) {
      auto const equals   = token.find('=');
      auto const attached = equals != std::string_view::npos;
      auto const match    = detail::resolve_long_option<Tree>(selected, attached ? token.substr(0, equals) : token);
      if (!match.matched()) {
        continue;
      }
      mark(match);
      auto const& option = Tree.nodes_[match.command_index_].options_[match.option_index_];
      if (!match.negated_ && !attached && option_takes_value(effective_action(option)) && index < count) {
        ++index;
        step();
      }
      continue;
    }
    std::string_view const cluster = token.substr(1);
    for (std::size_t position = 0; position < cluster.size(); ++position) {
      auto const match = detail::resolve_short_option<Tree>(selected, cluster[position]);
      if (!match.matched()) {
        break;
      }
      mark(match);
      auto const& option = Tree.nodes_[match.command_index_].options_[match.option_index_];
      if (option_takes_value(effective_action(option))) {
        // The rest of the cluster is the value; with nothing left, the next token is.
        if (position + 1 == cluster.size() && index < count) {
          ++index;
          step();
        }
        break;
      }
    }
  }
  return result;
}

} // namespace etcli
