/// @file etcli-generate-man.cppm
/// @brief `etcli.generate:man` — `man(7)` pages, one per command.
///
/// The layout is etcli-zig's, section for section, so a program's page does not
/// change when it moves from Zig to C++: NAME, SYNOPSIS, DESCRIPTION,
/// COMMANDS, OPTIONS, FLAG GROUPS (etcli-cpp's constraint groups keep etcli-zig's
/// name for them), ENVIRONMENT, ARGUMENTS and the sections only the documentation
/// table supplies. The date defaults to 1970-01-01 so output is reproducible.
///
/// Text is escaped for roff: a backslash becomes `\e`, a line that starts with
/// `.` or `'` is protected with `\&`, dashes in option names become `\-` and
/// double quotes in a header field become `\(dq`.

export module etcli.generate:man;

import etcli;
import :common;
import :docs;
import std;

namespace etcli {

/// @brief How a man page is drawn.
export struct man_options {
  /// @brief The manual section in the `.TH` line, 1 to 9; anything else writes nothing.
  std::uint8_t section_{1};
  /// @brief The `.TH` title; empty means the page name in upper case.
  std::string_view title_{};
  /// @brief The `.TH` date; empty means `1970-01-01`, so output is reproducible.
  std::string_view date_{};
  /// @brief The `.TH` source field, such as `tool 1.2.0`.
  std::string_view source_{};
  /// @brief The `.TH` manual field, such as `User Commands`.
  std::string_view manual_{};
  /// @brief Whether OPTIONS lists the options of ancestors too.
  bool include_inherited_options_{true};
  /// @brief List hidden commands and options too.
  bool include_hidden_{false};
  /// @brief List deprecated commands and options.
  bool include_deprecated_{true};
};

/// @brief The man options a constant form uses when none are named.
export inline constexpr man_options default_man_options{};

namespace detail {

/// @brief Write text as roff body text: `\` as `\e`, and `\&` before a line that starts with `.` or `'`.
/// @param sink The destination.
/// @param text The text.
/// @param quoted Whether a double quote becomes `\(dq`, as in a header field.
constexpr auto write_roff(text_sink& sink, std::string_view text, bool quoted = false) -> void {
  auto line_start = true;
  for (char const character : text) {
    if (line_start && (character == '.' || character == '\'')) {
      sink.write("\\&");
    }
    if (character == '\\') {
      sink.write("\\e");
    } else if (quoted && character == '"') {
      sink.write("\\(dq");
    } else {
      sink.write(character);
    }
    line_start = character == '\n';
  }
}

/// @brief Write an option spelling: dashes become `\-`.
/// @param sink The destination.
/// @param text The spelling.
constexpr auto write_roff_option(text_sink& sink, std::string_view text) -> void {
  for (char const character : text) {
    if (character == '-') {
      sink.write("\\-");
    } else if (character == '\\') {
      sink.write("\\e");
    } else {
      sink.write(character);
    }
  }
}

/// @brief Write text inside a line: only the backslash needs escaping.
/// @param sink The destination.
/// @param text The text.
constexpr auto write_roff_inline(text_sink& sink, std::string_view text) -> void {
  for (char const character : text) {
    if (character == '\\') {
      sink.write("\\e");
    } else {
      sink.write(character);
    }
  }
}

/// @brief Write a text as a man page shows a default of this kind.
/// @param sink The destination.
/// @param kind The value kind.
/// @param text The declared default.
constexpr auto write_man_default(text_sink& sink, value_kind kind, std::string_view text) -> void {
  switch (kind) {
  case value_kind::boolean:
    if (auto const flag = convert_boolean(text)) {
      sink.write(*flag ? "true" : "false");
      return;
    }
    break;
  case value_kind::signed_integer:
    if (auto const number = convert_signed_integer(text)) {
      write_signed(*number, sink);
      return;
    }
    break;
  case value_kind::unsigned_integer:
    if (auto const number = convert_unsigned_integer(text)) {
      write_unsigned(*number, sink);
      return;
    }
    break;
  case value_kind::duration:
    if (auto const nanoseconds = duration_of(text)) {
      write_duration(*nanoseconds, sink);
      return;
    }
    break;
  case value_kind::text:
  case value_kind::path:
  case value_kind::choice:
    sink.write('"');
    write_roff(sink, text);
    sink.write('"');
    return;
  case value_kind::floating:
    break;
  }
  write_roff(sink, text);
}

/// @brief Write `Deprecated[; use <replacement>][; <message>].`
/// @tparam Caps Capacity profile of the deprecation.
/// @param sink The destination.
/// @param note The deprecation.
template <capacities Caps>
constexpr auto write_deprecation_text(text_sink& sink, deprecation<Caps> const& note) -> void {
  sink.write("Deprecated");
  if (!note.replacement_.empty()) {
    put(sink, "; use ", note.replacement_.view());
  }
  if (!note.message_.empty()) {
    put(sink, "; ", note.message_.view());
  }
  sink.write('.');
}

/// @brief Write the value placeholder of an option, or nothing when it takes none.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option.
template <capacities Caps>
constexpr auto write_man_value(text_sink& sink, option_node<Caps> const& option) -> void {
  if (!takes_value(option)) {
    return;
  }
  if (option.value_ == value_kind::choice) {
    for (std::size_t index = 0; index < option.completion_.candidates_.size(); ++index) {
      if (index > 0) {
        sink.write('|');
      }
      write_roff_inline(sink, option.completion_.candidates_[index].view());
    }
    return;
  }
  write_roff_inline(sink, option.value_name_.empty() ? kind_placeholder(option.value_) : option.value_name_.view());
}

/// @brief Whether the placeholder of an option is not empty.
/// @tparam Caps Capacity profile of the option.
/// @param option The option.
/// @return True when `write_man_value` writes something.
template <capacities Caps>
constexpr auto has_man_value(option_node<Caps> const& option) -> bool {
  if (!takes_value(option)) {
    return false;
  }
  if (option.value_ == value_kind::choice) {
    return option.completion_.candidates_.size() > 0;
  }
  return !option.value_name_.empty() || !kind_placeholder(option.value_).empty();
}

/// @brief Write one option's entry of the OPTIONS section.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option.
template <capacities Caps>
constexpr auto write_man_option(text_sink& sink, option_node<Caps> const& option) -> void {
  auto const value = has_man_value(option);
  auto const spell = [&](std::string_view name) {
    write_roff_option(sink, name);
    if (value) {
      sink.write(' ');
      write_man_value(sink, option);
    }
  };
  sink.write(".TP\n.B ");
  spell(option.long_name_.view());
  if (option.short_name_ != no_short_name) {
    sink.write(", ");
    auto const text = std::array<char, 2>{'-', option.short_name_};
    spell(std::string_view{text.data(), 2});
  }
  for (std::size_t index = 0; index < option.aliases_.size(); ++index) {
    sink.write(", ");
    spell(option.aliases_[index].view());
  }
  auto const action = effective_action(option);
  put(sink, "\ntype: ", action == option_action::count ? "count" : kind_name(option.value_));
  if (action == option_action::append || action == option_action::count) {
    sink.write(", repeatable");
  }
  if (value) {
    sink.write(", value: ");
    write_man_value(sink, option);
  }
  if (option.required_) {
    sink.write(", required");
  }
  if (!option.default_value_.empty()) {
    sink.write(", default: ");
    write_man_default(sink, option.value_, option.default_value_.view());
  }
  if (!option.description_.empty()) {
    sink.write('\n');
    write_roff(sink, option.description_.view());
  }
  if (option.visibility_ == visibility::deprecated) {
    sink.write('\n');
    std::array<char, 2 * (Caps.max_name_ + Caps.max_text_) + 32> note{};
    text_sink                                                    text{std::span<char>{note}};
    write_deprecation_text(text, option.deprecation_);
    write_roff(sink, text.view());
  }
  sink.write('\n');
}

/// @brief The label a constraint kind has in FLAG GROUPS.
/// @param kind The kind.
/// @return `mutually exclusive`, `at least one required` or `exactly one required`.
constexpr auto group_label(constraint_kind kind) -> std::string_view {
  switch (kind) {
  case constraint_kind::mutual_exclusion:
    return "mutually exclusive";
  case constraint_kind::at_least_one:
    return "at least one required";
  case constraint_kind::exactly_one:
    return "exactly one required";
  }
  return {};
}

/// @brief Whether a constraint group is listed: it has members and each is a listed option.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command that declares the group.
/// @param group The group.
/// @param inherited Whether options of ancestors are among the listed ones.
/// @param what The listing.
/// @return True when every member is listed.
template <capacities Caps>
constexpr auto group_listed(command_tree<Caps> const& tree, std::size_t command, constraint_node<Caps> const& group,
                            bool inherited, listing what) -> bool {
  if (group.members_.size() == 0) {
    return false;
  }
  for (std::size_t member = 0; member < group.members_.size(); ++member) {
    auto found = false;
    for_each_option(tree, command, inherited, what, [&](auto const& option, bool) {
      found = found || option.long_name_.view() == group.members_[member].view();
    });
    if (!found) {
      return false;
    }
  }
  return true;
}

/// @brief Write the lines of a text list, separated by paragraph breaks.
/// @tparam Docs The documentation profile.
/// @param sink The destination.
/// @param list The list.
template <doc_capacities Docs>
constexpr auto write_paragraphs(text_sink& sink, doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> const& list) -> void {
  for (std::size_t index = 0; index < list.count_; ++index) {
    if (index > 0) {
      sink.write(".PP\n");
    }
    write_roff(sink, list.items_.at(index).view());
    sink.write('\n');
  }
}

/// @brief Write the page of one command.
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param document The command's document, or null.
/// @param sink The destination.
/// @param options How to draw the page.
template <capacities Caps, doc_capacities Docs>
constexpr auto write_man_page(command_tree<Caps> const& tree, std::size_t command, document_spec<Docs> const* document,
                              text_sink& sink, man_options const& options) -> void {
  auto const  what = listing{.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
  auto const& node = tree.nodes_.at(command);

  std::array<char, Caps.max_nodes_*(Caps.max_name_ + 1)> name_storage{};
  text_sink                                              name{std::span<char>{name_storage}};
  write_names(tree, command, name, "-", true);

  sink.write(".TH \"");
  if (options.title_.empty()) {
    for (char const character : name.view()) {
      sink.write(character >= 'a' && character <= 'z' ? static_cast<char>(character - 'a' + 'A') : character);
    }
  } else {
    write_roff(sink, options.title_, true);
  }
  put(sink, "\" \"", static_cast<char>('0' + options.section_), "\" \"");
  write_roff(sink, options.date_.empty() ? std::string_view{"1970-01-01"} : options.date_, true);
  sink.write("\" \"");
  write_roff(sink, options.source_, true);
  sink.write("\" \"");
  write_roff(sink, options.manual_, true);
  sink.write("\"\n");

  sink.write(".SH NAME\n");
  write_roff(sink, name.view());
  if (!node.summary_.empty()) {
    sink.write(" \\- ");
    write_roff(sink, node.summary_.view());
  }
  sink.write('\n');

  auto any_option = false;
  for_each_option(tree, command, options.include_inherited_options_, what,
                  [&any_option](auto const&, bool) { any_option = true; });
  auto const any_child = has_listed_child(tree, command, what);

  sink.write(".SH SYNOPSIS\n.B ");
  write_names(tree, command, sink, " ", true);
  sink.write('\n');
  if (any_option || any_child || node.positional_count_ > 0) {
    sink.write(".RI \"");
    if (any_option) {
      sink.write(" [OPTIONS]");
    }
    if (any_child) {
      sink.write(" <command>");
    }
    for (std::size_t index = 0; index < node.positional_count_; ++index) {
      auto const& positional = node.positionals_.at(index);
      put(sink, positional.required_ ? " <" : " [", positional.name_.view(), positional.maximum_count_ > 1 ? "..." : "",
          positional.required_ ? ">" : "]");
    }
    sink.write("\"\n");
  }

  auto const lead = node.description_.empty() ? node.summary_.view() : node.description_.view();
  if (!lead.empty()) {
    sink.write(".SH DESCRIPTION\n");
    write_roff(sink, lead);
    sink.write('\n');
  }

  if (any_child) {
    sink.write(".SH COMMANDS\n");
    for (std::size_t index = 0; index < tree.count_; ++index) {
      auto const& child = tree.nodes_.at(index);
      if (child.parent_ != command || !is_listed(child.visibility_, what)) {
        continue;
      }
      sink.write(".TP\n.B ");
      write_roff(sink, child.name_.view());
      for (std::size_t alias = 0; alias < child.aliases_.size(); ++alias) {
        sink.write(", ");
        write_roff(sink, child.aliases_[alias].view());
      }
      sink.write('\n');
      if (!child.summary_.empty()) {
        write_roff(sink, child.summary_.view());
        sink.write('\n');
      }
      if (child.visibility_ == visibility::deprecated) {
        std::array<char, 2 * (Caps.max_name_ + Caps.max_text_) + 32> note{};
        text_sink                                                    text{std::span<char>{note}};
        write_deprecation_text(text, child.deprecation_);
        write_roff(sink, text.view());
        sink.write('\n');
      }
    }
  }

  if (any_option) {
    sink.write(".SH OPTIONS\n");
    for_each_option(tree, command, options.include_inherited_options_, what,
                    [&sink](auto const& option, bool) { write_man_option(sink, option); });
  }

  auto any_group = false;
  for (std::size_t index = 0; index < node.constraint_count_; ++index) {
    any_group = any_group || group_listed(tree, command, node.constraints_.at(index), options.include_inherited_options_, what);
  }
  if (any_group) {
    sink.write(".SH FLAG GROUPS\n");
    for (std::size_t index = 0; index < node.constraint_count_; ++index) {
      auto const& group = node.constraints_.at(index);
      if (!group_listed(tree, command, group, options.include_inherited_options_, what)) {
        continue;
      }
      sink.write(".TP\n.B ");
      write_roff(sink, group.name_.empty() ? std::string_view{"constraint"} : group.name_.view());
      put(sink, "\n", group_label(group.kind_), ": ");
      for (std::size_t member = 0; member < group.members_.size(); ++member) {
        if (member > 0) {
          sink.write(", ");
        }
        write_roff_option(sink, group.members_[member].view());
      }
      sink.write('\n');
    }
  }

  auto any_environment = false;
  for_each_option(tree, command, options.include_inherited_options_, what, [&any_environment](auto const& option, bool) {
    any_environment = any_environment || !option.environment_.empty();
  });
  if (any_environment) {
    sink.write(".SH ENVIRONMENT\n");
    for_each_option(tree, command, options.include_inherited_options_, what, [&sink](auto const& option, bool) {
      if (option.environment_.empty()) {
        return;
      }
      sink.write(".TP\n.B ");
      write_roff(sink, option.environment_.view());
      sink.write("\nFallback source for ");
      write_roff_option(sink, option.long_name_.view());
      sink.write(
          " when invoked through run or with_environment. The runner applies env-backed values on the resolved command path "
          "before parsing. The parse and dispatch functions do not read the environment.\n");
    });
  }

  if (node.positional_count_ > 0) {
    sink.write(".SH ARGUMENTS\n");
    for (std::size_t index = 0; index < node.positional_count_; ++index) {
      auto const& positional = node.positionals_.at(index);
      sink.write(".TP\n.I ");
      write_roff(sink, positional.name_.view());
      put(sink, "\ntype: ", kind_name(positional.value_));
      if (positional.maximum_count_ > 1) {
        sink.write(", repeatable");
      }
      if (!positional.required_) {
        sink.write(", optional");
      }
      if (!positional.default_value_.empty()) {
        sink.write(", default: ");
        write_man_default(sink, positional.value_, positional.default_value_.view());
      }
      if (!positional.description_.empty()) {
        sink.write('\n');
        write_roff(sink, positional.description_.view());
      }
      sink.write('\n');
    }
  }

  if (document == nullptr) {
    return;
  }
  auto const& doc = *document;

  if (doc.examples_.count_ > 0) {
    sink.write(".SH EXAMPLES\n");
    for (std::size_t index = 0; index < doc.examples_.count_; ++index) {
      auto const& example = doc.examples_.items_.at(index);
      if (!example.title_.empty()) {
        sink.write(".SS ");
        write_roff(sink, example.title_.view());
        sink.write('\n');
      }
      sink.write(".TP\n.B ");
      write_roff(sink, example.command_.view());
      sink.write('\n');
      if (!example.description_.empty()) {
        write_roff(sink, example.description_.view());
        sink.write('\n');
      }
    }
  }

  if (doc.exit_codes_.count_ > 0) {
    sink.write(".SH EXIT STATUS\n");
    for (std::size_t index = 0; index < doc.exit_codes_.count_; ++index) {
      sink.write(".TP\n.B ");
      write_unsigned(doc.exit_codes_.items_.at(index).code_, sink);
      sink.write('\n');
      write_roff(sink, doc.exit_codes_.items_.at(index).description_.view());
      sink.write('\n');
    }
  }

  if (doc.notes_.count_ > 0) {
    sink.write(".SH NOTES\n");
    write_paragraphs<Docs>(sink, doc.notes_);
  }

  if (doc.files_.count_ > 0) {
    sink.write(".SH FILES\n");
    for (std::size_t index = 0; index < doc.files_.count_; ++index) {
      sink.write(".TP\n.I ");
      write_roff(sink, doc.files_.items_.at(index).view());
      sink.write('\n');
    }
  }

  if (!doc.homepage_.empty() || !doc.source_url_.empty() || !doc.version_.empty()) {
    sink.write(".SH PROJECT\n");
    if (!doc.homepage_.empty()) {
      sink.write(".TP\n.B Homepage\n");
      write_roff(sink, doc.homepage_.view());
      sink.write('\n');
    }
    if (!doc.source_url_.empty()) {
      sink.write(".TP\n.B Source\n");
      write_roff(sink, doc.source_url_.view());
      sink.write('\n');
    }
    if (!doc.version_.empty()) {
      sink.write(".TP\n.B Version\n");
      write_roff(sink, doc.version_.view());
      sink.write('\n');
    }
  }

  if (doc.bugs_.count_ > 0) {
    sink.write(".SH BUGS\n");
    write_paragraphs<Docs>(sink, doc.bugs_);
  }

  if (doc.authors_.count_ > 0) {
    sink.write(".SH AUTHORS\n");
    write_paragraphs<Docs>(sink, doc.authors_);
  }

  if (!doc.license_.empty() || !doc.copyright_.empty()) {
    sink.write(".SH COPYRIGHT\n");
    if (!doc.copyright_.empty()) {
      write_roff(sink, doc.copyright_.view());
      sink.write('\n');
    }
    if (!doc.license_.empty()) {
      if (!doc.copyright_.empty()) {
        sink.write(".PP\n");
      }
      sink.write("License: ");
      write_roff(sink, doc.license_.view());
      sink.write('\n');
    }
  }

  if (doc.see_also_.count_ > 0) {
    sink.write(".SH SEE ALSO\n");
    for (std::size_t index = 0; index < doc.see_also_.count_; ++index) {
      if (index > 0) {
        sink.write(", ");
      }
      write_roff(sink, doc.see_also_.items_.at(index).view());
    }
    sink.write('\n');
  }
}

/// @brief The listing a man page's options ask for.
/// @param options The man options.
/// @return The listing.
constexpr auto man_listing(man_options const& options) -> listing {
  return {.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
}

} // namespace detail

/// @brief Write the man page name of a command: the root's name and the path joined with `-`.
///
/// `tool-remote-add` for `tool remote add`. It does not check that
/// the command exists; a command outside the tree writes nothing.
///
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param sink The destination.
/// @return What was written, what was required, and whether it truncated.
export template <capacities Caps>
constexpr auto man_page_name(command_tree<Caps> const& tree, std::size_t command, text_sink& sink) -> render_result {
  if (command < tree.count_) {
    detail::write_names(tree, command, sink, "-", true);
  }
  return sink.result();
}

/// @brief How many pages `man_pages` writes: the root and every listed descendant.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param options How the pages are drawn; only the listing matters.
/// @return The number of pages.
export template <capacities Caps>
[[nodiscard]] constexpr auto man_page_count(command_tree<Caps> const& tree, man_options const& options = {}) -> std::size_t {
  std::size_t count = 0;
  for (std::size_t command = 0; command < tree.count_; ++command) {
    count += detail::command_listed(tree, command, detail::man_listing(options)) ? 1 : 0;
  }
  return count;
}

/// @brief The command of the n-th page `man_pages` writes, depth first.
/// @tparam Caps Capacity profile of the tree.
/// @param tree The declaration tree.
/// @param ordinal Which page, from 0; the root is page 0.
/// @param options How the pages are drawn; only the listing matters.
/// @return The command's pre-order index, or `npos` when there is no such page.
export template <capacities Caps>
[[nodiscard]] constexpr auto man_page_command(command_tree<Caps> const& tree, std::size_t ordinal,
                                              man_options const& options = {}) -> std::size_t {
  std::size_t seen = 0;
  for (std::size_t command = 0; command < tree.count_; ++command) {
    if (detail::command_listed(tree, command, detail::man_listing(options)) && seen++ == ordinal) {
      return command;
    }
  }
  return npos;
}

/// @brief Write the page of one command.
///
/// The sections are those listed at the top of this file, each left out when empty. A section
/// outside 1 to 9, or a command outside the tree, writes nothing. A sink too
/// small keeps counting, so `required_` is the size the whole page needs.
///
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile of the table.
/// @tparam Count The number of documented commands in the table.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param docs The documentation table, or `etcli::no_docs`.
/// @param sink The destination.
/// @param options How to draw the page.
/// @return What was written, what was required, and whether it truncated.
export template <capacities Caps, doc_capacities Docs, std::size_t Count>
constexpr auto man_page(command_tree<Caps> const& tree, std::size_t command, doc_table<Docs, Count> const& docs, text_sink& sink,
                        man_options const& options = {}) -> render_result {
  if (command >= tree.count_ || options.section_ < 1 || options.section_ > 9) {
    return sink.result();
  }
  detail::write_man_page(tree, command, docs.find(command), sink, options);
  return sink.result();
}

/// @brief Write the pages of the root and every listed descendant, depth first, one after another.
///
/// Each page ends with a newline and begins with its own `.TH` line. Use
/// `man_page_count` and `man_page_command` with `man_page` to write them one by
/// one, for example to separate files.
///
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile of the table.
/// @tparam Count The number of documented commands in the table.
/// @param tree The declaration tree.
/// @param docs The documentation table, or `etcli::no_docs`.
/// @param sink The destination.
/// @param options How to draw the pages.
/// @return What was written, what was required, and whether it truncated.
export template <capacities Caps, doc_capacities Docs, std::size_t Count>
constexpr auto man_pages(command_tree<Caps> const& tree, doc_table<Docs, Count> const& docs, text_sink& sink,
                         man_options const& options = {}) -> render_result {
  for (std::size_t ordinal = 0; ordinal < man_page_count(tree, options); ++ordinal) {
    static_cast<void>(man_page(tree, man_page_command(tree, ordinal, options), docs, sink, options));
  }
  return sink.result();
}

/// @brief One command's man page as a constant, sized at compile time.
///
/// `constexpr auto page = etcli::man_page<tree, "copy">();`; `""` is the root.
/// The documentation table and the options are objects with static storage, such
/// as an `inline constexpr` table and an `inline constexpr man_options`.
///
/// @tparam Tree The declaration tree.
/// @tparam Path The command's canonical path without the root.
/// @tparam Docs The documentation table; default `etcli::no_docs`.
/// @tparam Options How to draw the page.
/// @return The page.
export template <auto const& Tree, detail::path_literal Path, auto const& Docs = no_docs,
                 man_options const& Options = default_man_options>
[[nodiscard]] consteval auto man_page() {
  constexpr auto command = detail::command_for_path<Tree>(Path.view());
  static_assert(command != npos, "etcli generate: the path names no command of the tree");
  static_assert(Options.section_ >= 1 && Options.section_ <= 9, "etcli generate: the man section must be 1 to 9");
  return detail::make_generated<decltype([](text_sink& sink) { return man_page(Tree, command, Docs, sink, Options); })>();
}

/// @brief One command's man page name as a constant.
/// @tparam Tree The declaration tree.
/// @tparam Path The command's canonical path without the root.
/// @return The name, such as `tool-remote-add`.
export template <auto const& Tree, detail::path_literal Path>
[[nodiscard]] consteval auto man_page_name() {
  constexpr auto command = detail::command_for_path<Tree>(Path.view());
  static_assert(command != npos, "etcli generate: the path names no command of the tree");
  return detail::make_generated<decltype([](text_sink& sink) { return man_page_name(Tree, command, sink); })>();
}

} // namespace etcli
