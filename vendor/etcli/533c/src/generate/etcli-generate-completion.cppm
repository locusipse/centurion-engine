/// @file etcli-generate-completion.cppm
/// @brief `etcli.generate:completion` — shell completion scripts for bash, zsh and
/// fish (SPEC-SHELL-1 to -8, -10).
///
/// All three shells work the same way, as etcli-zig's do: read the words typed so
/// far, drop dash-led words and the value word after each option that takes one,
/// join the rest into a path, and offer the candidates for that path. Bash drives
/// that with a function and `compgen`, zsh with the same shape and `_describe`
/// (so descriptions show), fish with one flat `complete` line per candidate gated
/// by a path-match helper. The scripts are the same text etcli-zig writes for the
/// same tree, which is what lets a program's completion not change when it moves
/// from Zig to C++ (SPEC-GEN-4).
///
/// The words a script embeds are the declared candidates, written as they are, so
/// a candidate with a shell metacharacter or a space would change the script's
/// meaning (`compgen -W` expands its word list a second time). `etcli::valid`
/// refuses such a candidate when the tree is validated, as etcli-zig does
/// (SPEC-SHELL-11), so a generator never meets one.

export module etcli.generate:completion;

import etcli;
import :common;
import std;

namespace etcli {

namespace detail {

/// @brief Write text escaped for a zsh double-quoted word.
/// @param sink The destination.
/// @param text The text.
/// @param description Whether it is a description, which also escapes `:` (the
///        name and description separator), `$` and the backtick.
constexpr auto write_zsh_escaped(text_sink& sink, std::string_view text, bool description) -> void {
  for (char const character : text) {
    if (character == '\\' || character == '"' || (description && (character == ':' || character == '$' || character == '`'))) {
      sink.write('\\');
    }
    sink.write(character);
  }
}

/// @brief Write text escaped for a fish single-quoted word.
/// @param sink The destination.
/// @param text The text.
constexpr auto write_fish_quoted(text_sink& sink, std::string_view text) -> void {
  for (char const character : text) {
    if (character == '\\' || character == '\'') {
      sink.write('\\');
    }
    sink.write(character);
  }
}

/// @brief Write the spellings a `case` pattern lists for an option: the long
///        name, the aliases and the short name, separated by `|`.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option.
/// @param quote Whether each spelling is single-quoted and spaces separate them (fish).
/// @param attached Whether the long spellings end in `=*` and the short is left out.
template <capacities Caps>
constexpr auto write_case_names(text_sink& sink, option_node<Caps> const& option, bool quote, bool attached) -> void {
  auto       first = true;
  auto const spell = [&](std::string_view name, std::string_view suffix) {
    if (!first) {
      sink.write(quote ? " " : "|");
    }
    first = false;
    if (quote) {
      sink.write('\'');
      write_fish_quoted(sink, name);
      sink.write('\'');
    } else {
      put(sink, name, suffix);
    }
  };
  spell(option.long_name_.view(), attached ? "=*" : "");
  for (std::size_t index = 0; index < option.aliases_.size(); ++index) {
    spell(option.aliases_[index].view(), attached ? "=*" : "");
  }
  if (!attached && option.short_name_ != no_short_name) {
    auto const text = std::array<char, 2>{'-', option.short_name_};
    spell(std::string_view{text.data(), 2}, "");
  }
}

/// @brief Write `--long -s`, as a script's flag list holds an option.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option.
template <capacities Caps>
constexpr auto write_flag_names(text_sink& sink, option_node<Caps> const& option) -> void {
  sink.write(option.long_name_.view());
  if (option.short_name_ != no_short_name) {
    put(sink, " -", option.short_name_);
  }
}

/// @brief Write the candidates of a command's positionals, space separated.
/// @tparam Caps Capacity profile of the command.
/// @param command The command.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_positional_values(command_node<Caps> const& command, text_sink& sink) -> void {
  auto first = true;
  for (std::size_t index = 0; index < command.positional_count_; ++index) {
    auto const& metadata = command.positionals_.at(index).completion_;
    if (!is_word_list(metadata.kind_)) {
      continue;
    }
    for (std::size_t word = 0; word < metadata.candidates_.size(); ++word) {
      if (!first) {
        sink.write(' ');
      }
      first = false;
      sink.write(metadata.candidates_[word].view());
    }
  }
}

/// @brief Write the candidates of a command's positionals as zsh words.
/// @tparam Caps Capacity profile of the command.
/// @param command The command.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_positional_zsh_words(command_node<Caps> const& command, text_sink& sink) -> void {
  auto first = true;
  for (std::size_t index = 0; index < command.positional_count_; ++index) {
    auto const& metadata = command.positionals_.at(index).completion_;
    if (!is_word_list(metadata.kind_)) {
      continue;
    }
    for (std::size_t word = 0; word < metadata.candidates_.size(); ++word) {
      if (!first) {
        sink.write(' ');
      }
      first = false;
      sink.write('"');
      write_zsh_escaped(sink, metadata.candidates_[word].view(), false);
      sink.write('"');
    }
  }
}

/// @brief Write a command's listed children, space separated.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the parent.
/// @param what The listing.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_child_names(command_tree<Caps> const& tree, std::size_t command, listing what, text_sink& sink) -> void {
  auto first = true;
  for (std::size_t index = 0; index < tree.count_; ++index) {
    auto const& node = tree.nodes_.at(index);
    if (node.parent_ != command || !is_listed(node.visibility_, what)) {
      continue;
    }
    if (!first) {
      sink.write(' ');
    }
    first = false;
    sink.write(node.name_.view());
  }
}

/// @brief Write a command's listed children as zsh `"name:description"` pairs.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the parent.
/// @param what The listing.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_child_pairs(command_tree<Caps> const& tree, std::size_t command, listing what, text_sink& sink) -> void {
  auto first = true;
  for (std::size_t index = 0; index < tree.count_; ++index) {
    auto const& node = tree.nodes_.at(index);
    if (node.parent_ != command || !is_listed(node.visibility_, what)) {
      continue;
    }
    if (!first) {
      sink.write(' ');
    }
    first = false;
    sink.write('"');
    write_zsh_escaped(sink, node.name_.view(), false);
    sink.write(':');
    write_zsh_escaped(sink, node.summary_.view(), true);
    sink.write('"');
  }
}

/// @brief Write the flag list of a command: every listed option it accepts, then `--help -h`.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param what The listing.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_flag_list(command_tree<Caps> const& tree, std::size_t command, listing what, text_sink& sink) -> void {
  for_each_option(tree, command, true, what, [&sink](auto const& option, bool) {
    write_flag_names(sink, option);
    sink.write(' ');
  });
  sink.write("--help -h");
}

/// @brief Write the flag pairs of a command for zsh: every listed option it accepts, then help.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param what The listing.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_flag_pairs(command_tree<Caps> const& tree, std::size_t command, listing what, text_sink& sink) -> void {
  for_each_option(tree, command, true, what, [&sink](auto const& option, bool) {
    sink.write('"');
    write_zsh_escaped(sink, option.long_name_.view(), false);
    sink.write(':');
    write_zsh_escaped(sink, option.description_.view(), true);
    sink.write("\" ");
    if (option.short_name_ != no_short_name) {
      put(sink, "\"-", option.short_name_, ":");
      write_zsh_escaped(sink, option.description_.view(), true);
      sink.write("\" ");
    }
  });
  sink.write("\"--help:Show help\" \"-h:Show help\"");
}

/// @brief Call a function for the root and each listed descendant, in pre-order.
/// @tparam Caps Capacity profile of the tree.
/// @tparam Function A callable taking a command index.
/// @param tree The declaration tree.
/// @param what The listing.
/// @param function The callable.
template <capacities Caps, typename Function>
constexpr auto for_each_listed_command(command_tree<Caps> const& tree, listing what, Function&& function) -> void {
  for (std::size_t command = 0; command < tree.count_; ++command) {
    if (command_listed(tree, command, what)) {
      function(command);
    }
  }
}

/// @brief Write the path label of a command: its names below the root, spaces between.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param sink The destination.
template <capacities Caps>
constexpr auto write_path_label(command_tree<Caps> const& tree, std::size_t command, text_sink& sink) -> void {
  write_names(tree, command, sink, " ", false);
}

/// @brief Write the shell lines that set the replies for a bash value source.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option whose completion is written.
/// @param kind The effective completion kind.
/// @param prefix The shell expression holding the text typed so far, quoted.
template <capacities Caps>
constexpr auto write_bash_reply(text_sink& sink, option_node<Caps> const& option, completion_kind kind, std::string_view prefix)
    -> void {
  switch (kind) {
  case completion_kind::choices:
  case completion_kind::static_values:
    sink.write("COMPREPLY=( $(compgen -W \"");
    write_words(option.completion_, sink);
    put(sink, "\" -- ", prefix, ") )");
    break;
  case completion_kind::files:
    put(sink, "COMPREPLY=( $(compgen -f -- ", prefix, ") )");
    break;
  case completion_kind::directories:
    put(sink, "COMPREPLY=( $(compgen -d -- ", prefix, ") )");
    break;
  case completion_kind::dynamic:
    put(sink, "COMPREPLY=( $(compgen -W \"$(\"${COMP_WORDS[0]}\" __complete ", option.long_name_.view(), " ", prefix, ")\" -- ",
        prefix, ") )");
    break;
  case completion_kind::none:
    break;
  }
}

/// @brief Write the zsh statement that offers a value source and returns.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option whose completion is written.
/// @param kind The effective completion kind.
/// @param prefix The shell expression holding the text typed so far, quoted.
template <capacities Caps>
constexpr auto write_zsh_reply(text_sink& sink, option_node<Caps> const& option, completion_kind kind, std::string_view prefix)
    -> void {
  switch (kind) {
  case completion_kind::choices:
  case completion_kind::static_values:
    sink.write("_values 'values'");
    for (std::size_t index = 0; index < option.completion_.candidates_.size(); ++index) {
      sink.write(" \"");
      write_zsh_escaped(sink, option.completion_.candidates_[index].view(), false);
      sink.write('"');
    }
    sink.write("; return ;;");
    break;
  case completion_kind::files:
    sink.write("_files; return ;;");
    break;
  case completion_kind::directories:
    sink.write("_files -/; return ;;");
    break;
  case completion_kind::dynamic:
    put(sink, "compadd -- ${(f)\"$(\"$words[1]\" __complete ", option.long_name_.view(), " ", prefix, ")\"}; return ;;");
    break;
  case completion_kind::none:
    break;
  }
}

/// @brief Write the bash script (SPEC-SHELL-2 to -8).
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param sink The destination.
/// @param what The listing.
template <capacities Caps>
constexpr auto write_bash_script(command_tree<Caps> const& tree, text_sink& sink, listing what) -> void {
  auto const root = tree.nodes_.at(0).name_.view();
  put(sink, "# ", root, " bash completion (auto-generated)\n");
  sink.write("# Source this file or place it in a directory loaded by bash-completion.\n\n");
  put(sink, "_", root, "() {\n");
  sink.write("    local cur prev path cmds flags values i value_prefix\n"
             "    cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
             "    prev=\"${COMP_WORDS[COMP_CWORD-1]}\"\n"
             "\n"
             "    path=\"\"\n"
             "    for (( i=1; i<COMP_CWORD; i++ )); do\n"
             "        case \"${COMP_WORDS[i]}\" in");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    for_each_option(tree, command, false, what, [&](auto const& option, bool) {
      if (!takes_value(option)) {
        return;
      }
      sink.write("\n            ");
      write_case_names(sink, option, false, false);
      sink.write(")\n                (( i++ ))\n                ;;\n");
    });
  });
  sink.write("\n"
             "            -*) ;;\n"
             "            *)\n"
             "                if [[ -z \"$path\" ]]; then\n"
             "                    path=\"${COMP_WORDS[i]}\"\n"
             "                else\n"
             "                    path=\"$path ${COMP_WORDS[i]}\"\n"
             "                fi\n"
             "                ;;\n"
             "        esac\n"
             "    done\n"
             "    case \"$path\" in\n");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    put(sink, "        \"");
    write_path_label(tree, command, sink);
    sink.write("\")\n            case \"$cur\" in\n");
    for_each_option(tree, command, true, what, [&](auto const& option, bool) {
      auto const kind = effective_kind(option);
      if (kind == completion_kind::none) {
        return;
      }
      sink.write("                ");
      write_case_names(sink, option, false, true);
      sink.write(")\n                    value_prefix=\"${cur#*=}\"\n                    ");
      write_bash_reply(sink, option, kind, "\"$value_prefix\"");
      sink.write("\n                    COMPREPLY=( \"${COMPREPLY[@]/#/${cur%%=*}=}\" )\n                    return ;;\n");
      if (takes_value(option) && option.short_name_ != no_short_name) {
        put(sink, "                -", option.short_name_,
            "*)\n                    value_prefix=\"${cur:2}\"\n                    ");
        write_bash_reply(sink, option, kind, "\"$value_prefix\"");
        sink.write("\n                    COMPREPLY=( \"${COMPREPLY[@]/#/${cur:0:2}}\" )\n                    return ;;\n");
      }
    });
    sink.write("            esac\n            case \"$prev\" in\n");
    for_each_option(tree, command, true, what, [&](auto const& option, bool) {
      auto const kind = effective_kind(option);
      if (kind == completion_kind::none) {
        return;
      }
      sink.write("                ");
      write_case_names(sink, option, false, false);
      sink.write(")\n                    ");
      write_bash_reply(sink, option, kind, "\"$cur\"");
      sink.write("; return ;;\n");
    });
    sink.write("            esac\n            ;;\n");
  });
  sink.write("    esac\n"
             "\n"
             "    case \"$path\" in\n");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    sink.write("        \"");
    write_path_label(tree, command, sink);
    sink.write("\")\n            cmds=\"");
    write_child_names(tree, command, what, sink);
    sink.write("\"\n            flags=\"");
    write_flag_list(tree, command, what, sink);
    sink.write("\"\n            values=\"");
    write_positional_values(tree.nodes_.at(command), sink);
    sink.write("\"\n            ;;\n");
  });
  sink.write("        *)\n"
             "            cmds=\"\"\n"
             "            flags=\"\"\n"
             "            ;;\n"
             "    esac\n"
             "\n"
             "    if [[ \"$cur\" == -* ]]; then\n"
             "        COMPREPLY=( $(compgen -W \"$flags\" -- \"$cur\") )\n"
             "    else\n"
             "        if [[ -n \"$cmds\" ]]; then\n"
             "            COMPREPLY=( $(compgen -W \"$cmds\" -- \"$cur\") )\n"
             "        else\n"
             "            COMPREPLY=( $(compgen -W \"$values\" -- \"$cur\") )\n"
             "        fi\n"
             "    fi\n"
             "}\n"
             "\n");
  put(sink, "complete -F _", root, " ", root, "\n");
}

/// @brief Write the zsh script.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param sink The destination.
/// @param what The listing.
template <capacities Caps>
constexpr auto write_zsh_script(command_tree<Caps> const& tree, text_sink& sink, listing what) -> void {
  auto const root = tree.nodes_.at(0).name_.view();
  put(sink, "#compdef ", root, "\n");
  put(sink, "# ", root, " zsh completion (auto-generated)\n\n");
  put(sink, "_", root, "() {\n");
  sink.write("    local cur prev path i value_prefix\n"
             "    cur=\"${words[CURRENT]}\"\n"
             "    prev=\"${words[CURRENT-1]}\"\n"
             "\n"
             "    path=\"\"\n"
             "    for (( i=2; i<CURRENT; i++ )); do\n"
             "        case \"${words[i]}\" in");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    for_each_option(tree, command, false, what, [&](auto const& option, bool) {
      if (!takes_value(option)) {
        return;
      }
      sink.write("\n            ");
      write_case_names(sink, option, false, false);
      sink.write(")\n                (( i++ ))\n                ;;\n");
    });
  });
  sink.write("\n"
             "            -*) ;;\n"
             "            *)\n"
             "                if [[ -z \"$path\" ]]; then\n"
             "                    path=\"${words[i]}\"\n"
             "                else\n"
             "                    path=\"$path ${words[i]}\"\n"
             "                fi\n"
             "                ;;\n"
             "        esac\n"
             "    done\n"
             "    case \"$path\" in\n");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    put(sink, "        \"");
    write_path_label(tree, command, sink);
    sink.write("\")\n            case \"$cur\" in\n");
    for_each_option(tree, command, true, what, [&](auto const& option, bool) {
      auto const kind = effective_kind(option);
      if (kind == completion_kind::none) {
        return;
      }
      sink.write("                ");
      write_case_names(sink, option, false, true);
      sink.write(")\n                    value_prefix=\"${cur#*=}\"\n                    compset -P \"${cur%%=*}=\"\n            "
                 "        ");
      write_zsh_reply(sink, option, kind, "\"$value_prefix\"");
      sink.write('\n');
      if (takes_value(option) && option.short_name_ != no_short_name) {
        put(sink, "                -", option.short_name_, "*)\n                    value_prefix=\"${cur[3,-1]}\"\n");
        put(sink, "                    compset -P \"-", option.short_name_, "\"\n                    ");
        write_zsh_reply(sink, option, kind, "\"$value_prefix\"");
        sink.write('\n');
      }
    });
    sink.write("            esac\n            case \"$prev\" in\n");
    for_each_option(tree, command, true, what, [&](auto const& option, bool) {
      auto const kind = effective_kind(option);
      if (kind == completion_kind::none) {
        return;
      }
      sink.write("                ");
      write_case_names(sink, option, false, false);
      sink.write(")\n                    ");
      write_zsh_reply(sink, option, kind, "\"$cur\"");
      sink.write('\n');
    });
    sink.write("            esac\n            ;;\n");
  });
  sink.write("    esac\n"
             "\n"
             "    local -a cmds flags values\n"
             "    case \"$path\" in\n");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    sink.write("        \"");
    write_path_label(tree, command, sink);
    sink.write("\")\n            cmds=(");
    write_child_pairs(tree, command, what, sink);
    sink.write(")\n            flags=(");
    write_flag_pairs(tree, command, what, sink);
    sink.write(")\n            values=(");
    write_positional_zsh_words(tree.nodes_.at(command), sink);
    sink.write(")\n            ;;\n");
  });
  sink.write("    esac\n"
             "\n"
             "    if [[ \"$cur\" == -* ]]; then\n"
             "        _describe -t flags 'flags' flags\n"
             "    else\n"
             "        if (( ${#cmds} )); then\n"
             "            _describe -t commands 'commands' cmds\n"
             "        else\n"
             "            _describe -t values 'values' values\n"
             "        fi\n"
             "    fi\n"
             "}\n"
             "\n");
  put(sink, "_", root, " \"$@\"\n");
}

/// @brief Write one fish `complete` line's common head: program, path gate.
/// @param sink The destination.
/// @param root The program name.
/// @param path The path the line is gated on.
constexpr auto write_fish_head(text_sink& sink, std::string_view root, std::string_view path) -> void {
  put(sink, "complete -c ", root, " -n '__fish_", root, "_path \"", path, "\"'");
}

/// @brief Write the fish script.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param sink The destination.
/// @param what The listing.
template <capacities Caps>
constexpr auto write_fish_script(command_tree<Caps> const& tree, text_sink& sink, listing what) -> void {
  auto const root = tree.nodes_.at(0).name_.view();
  put(sink, "# ", root, " fish completion (auto-generated)\n\n");
  put(sink, "function __fish_", root, "_path\n");
  sink.write("    set -l cmd (commandline -opc)\n"
             "    set -l path\n"
             "    set -l first 1\n"
             "    set -l skip_next 0\n"
             "    for word in $cmd[2..]\n"
             "        if test $skip_next -eq 1\n"
             "            set skip_next 0\n"
             "            continue\n"
             "        end\n"
             "        switch $word");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    for_each_option(tree, command, false, what, [&](auto const& option, bool) {
      if (!takes_value(option)) {
        return;
      }
      sink.write("\n            case ");
      write_case_names(sink, option, true, false);
      sink.write("\n                set skip_next 1\n                continue\n");
    });
  });
  sink.write("\n"
             "            case '-*'\n"
             "                continue\n"
             "        end\n"
             "        if test $first -eq 1\n"
             "            set path $word\n"
             "            set first 0\n"
             "        else\n"
             "            set path \"$path $word\"\n"
             "        end\n"
             "    end\n"
             "    test \"$path\" = \"$argv[1]\"\n"
             "end\n"
             "\n");
  for_each_listed_command(tree, what, [&](std::size_t command) {
    std::array<char, Caps.max_nodes_*(Caps.max_text_ + 1)> storage{};
    text_sink                                              label{std::span<char>{storage}};
    write_path_label(tree, command, label);
    auto const path = label.view();
    for (std::size_t index = 0; index < tree.count_; ++index) {
      auto const& child = tree.nodes_.at(index);
      if (child.parent_ != command || !is_listed(child.visibility_, what)) {
        continue;
      }
      write_fish_head(sink, root, path);
      sink.write(" -f -a '");
      write_fish_quoted(sink, child.name_.view());
      sink.write('\'');
      if (!child.summary_.empty()) {
        sink.write(" -d '");
        write_fish_quoted(sink, child.summary_.view());
        sink.write('\'');
      }
      sink.write('\n');
    }
    for_each_option(tree, command, false, what, [&](auto const& option, bool) {
      auto const kind = effective_kind(option);
      write_fish_head(sink, root, path);
      if (kind != completion_kind::files && kind != completion_kind::directories) {
        sink.write(" -f");
      }
      sink.write(" -l '");
      write_fish_quoted(sink, option.long_name_.view().substr(option.long_name_.view().starts_with("--") ? 2 : 1));
      sink.write('\'');
      if (option.short_name_ != no_short_name) {
        put(sink, " -s ", option.short_name_);
      }
      switch (kind) {
      case completion_kind::dynamic:
        put(sink, " -a '(", root, " __complete ", option.long_name_.view(), " (commandline -ct))'");
        break;
      case completion_kind::choices:
      case completion_kind::static_values:
        sink.write(" -a '");
        for (std::size_t index = 0; index < option.completion_.candidates_.size(); ++index) {
          if (index > 0) {
            sink.write(' ');
          }
          write_fish_quoted(sink, option.completion_.candidates_[index].view());
        }
        sink.write('\'');
        break;
      case completion_kind::directories:
        sink.write(" -a '(__fish_complete_directories)'");
        break;
      case completion_kind::files:
      case completion_kind::none:
        break;
      }
      if (!option.description_.empty()) {
        sink.write(" -d '");
        write_fish_quoted(sink, option.description_.view());
        sink.write('\'');
      }
      sink.write('\n');
    });
    std::array<char, Caps.max_positionals_ * Caps.max_candidates_*(Caps.max_text_ + 1) + 1> values{};
    text_sink                                                                               words{std::span<char>{values}};
    write_positional_values(tree.nodes_.at(command), words);
    if (!words.view().empty()) {
      write_fish_head(sink, root, path);
      sink.write(" -f -a '");
      write_fish_quoted(sink, words.view());
      sink.write("'\n");
    }
  });
}

} // namespace detail

/// @brief Write the completion script of a tree for one shell (SPEC-SHELL-1).
///
/// The script lists commands, options with their short forms and `--help`/`-h`,
/// the candidates of `choice` and static completions, files and directories,
/// values after an option, `--name=<prefix>` and, in bash and zsh, `-x<prefix>`;
/// a `dynamic_completion` runs `<program> __complete <--long> <prefix>`
/// (SPEC-SHELL-8). Hidden commands and options are left out unless
/// `include_hidden_` is set, deprecated ones when `include_deprecated_` is not.
/// Aliases of commands are not offered (SPEC-SHELL-10).
///
/// A sink too small keeps counting, so `required_` is the size the whole script
/// needs. Every candidate of a valid tree is shell-safe (SPEC-SHELL-11), so the
/// script never carries one that a shell would expand.
///
/// @tparam Shell The shell to write for.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param sink The destination.
/// @param options What to list.
/// @return What was written, what was required, and whether it truncated.
export template <shell Shell, capacities Caps>
constexpr auto completion_script(command_tree<Caps> const& tree, text_sink& sink, completion_options options = {})
    -> render_result {
  if (tree.count_ == 0) {
    return sink.result();
  }
  auto const what = detail::listing{.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
  switch (Shell) {
  case shell::bash:
    detail::write_bash_script(tree, sink, what);
    break;
  case shell::zsh:
    detail::write_zsh_script(tree, sink, what);
    break;
  case shell::fish:
    detail::write_fish_script(tree, sink, what);
    break;
  }
  return sink.result();
}

/// @brief A completion script as a constant, sized at compile time (SPEC-GEN-1).
///
/// `constexpr auto script = etcli::completion_script<etcli::shell::bash, tree>();`.
///
/// @tparam Shell The shell to write for.
/// @tparam Tree The declaration tree.
/// @tparam Options What to list; an object with static storage, such as an
///         `inline constexpr completion_options`.
/// @return The script.
export template <shell Shell, auto Tree, completion_options const& Options = default_completion_options>
[[nodiscard]] consteval auto completion_script() {
  return detail::make_generated<decltype([](text_sink& sink) { return completion_script<Shell>(Tree, sink, Options); })>();
}

} // namespace etcli
