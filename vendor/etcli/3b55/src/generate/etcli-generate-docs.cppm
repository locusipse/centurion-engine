/// @file etcli-generate-docs.cppm
/// @brief `etcli.generate:docs` — the documentation table: what only man pages and
/// the schema read, declared beside the tree and keyed by command path.
///
/// Man-page text runs to paragraphs. Kept in each command node, every command of
/// every tree would carry arrays sized for them whether or not the program writes
/// man pages, and the tree's `max_text_` would have to grow or apply to some
/// fields of a node and not others (ADR 0009). So the content lives in a table of
/// its own, with bounds of its own (`doc_capacities`), as handlers do: an entry
/// names a command by its path, and the table is checked against the tree when it
/// is declared. It never changes parsing, dispatch, results or help.
///
/// An entry's content is checked when `document` builds it, in constant
/// evaluation, and a failure names the rule with a `throw` of a string literal,
/// as the node-count rule of the core does: the compiler echoes the text.

export module etcli.generate:docs;

import etcli;
import :common;
import std;

namespace etcli {

/// @brief The bounds of a documentation table, separate from the tree's.
export struct doc_capacities {
  /// @brief Bytes in any stored string: an example, a note, a URL.
  std::size_t max_text_ = 256;
  /// @brief Examples of one command.
  std::size_t max_examples_ = 4;
  /// @brief Documented exit statuses of one command.
  std::size_t max_exit_codes_ = 6;
  /// @brief Entries of one text list: see also, notes, files, bugs, authors.
  std::size_t max_entries_ = 6;

  /// @brief Compare two profiles field by field.
  /// @return True when every bound is equal.
  [[nodiscard]] constexpr auto operator==(doc_capacities const&) const -> bool = default;
};

/// @brief The documentation profile used when none is named.
export inline constexpr doc_capacities default_doc_capacities{};

/// @brief A fixed-capacity list of documentation items.
/// @tparam Item The item type.
/// @tparam Capacity The most items it holds.
export template <typename Item, std::size_t Capacity>
struct doc_list {
  /// @brief Item storage; only the first @ref count_ are valid.
  std::array<Item, Capacity> items_{};
  /// @brief How many items are valid.
  std::size_t count_{};

  /// @brief Compare two lists by their contents.
  /// @return True when both hold the same items in order.
  [[nodiscard]] constexpr auto operator==(doc_list const&) const -> bool = default;
};

/// @brief One usage example (SPEC-DOC-2).
/// @tparam Docs The documentation profile.
export template <doc_capacities Docs = default_doc_capacities>
struct doc_example {
  /// @brief An optional heading; a non-empty title is unique within a command.
  fixed_string<Docs.max_text_> title_{};
  /// @brief The command line to show; not empty.
  fixed_string<Docs.max_text_> command_{};
  /// @brief An optional explanation shown under the command.
  fixed_string<Docs.max_text_> description_{};

  /// @brief Compare two examples by their text.
  /// @return True when every field is equal.
  [[nodiscard]] constexpr auto operator==(doc_example const&) const -> bool = default;
};

/// @brief One documented exit status (SPEC-DOC-2).
/// @tparam Docs The documentation profile.
export template <doc_capacities Docs = default_doc_capacities>
struct doc_exit_status {
  /// @brief The status; unique within a command.
  std::uint8_t code_{};
  /// @brief What the status means; not empty.
  fixed_string<Docs.max_text_> description_{};

  /// @brief Compare two statuses.
  /// @return True when the code and the text are equal.
  [[nodiscard]] constexpr auto operator==(doc_exit_status const&) const -> bool = default;
};

/// @brief The documentation of one command: what the man page and the schema add
///        to the tree (SPEC-DOC-2).
/// @tparam Docs The documentation profile.
export template <doc_capacities Docs = default_doc_capacities>
struct document_spec {
  /// @brief Usage examples, for the EXAMPLES section.
  doc_list<doc_example<Docs>, Docs.max_examples_> examples_{};
  /// @brief Exit statuses, for the EXIT STATUS section.
  doc_list<doc_exit_status<Docs>, Docs.max_exit_codes_> exit_codes_{};
  /// @brief Related pages such as `git(1)`, for SEE ALSO.
  doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> see_also_{};
  /// @brief Paragraphs for NOTES.
  doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> notes_{};
  /// @brief Files the command reads or writes, for FILES.
  doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> files_{};
  /// @brief Known bugs, for BUGS.
  doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> bugs_{};
  /// @brief Author lines, for AUTHORS.
  doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> authors_{};
  /// @brief The project's home page, in PROJECT.
  fixed_string<Docs.max_text_> homepage_{};
  /// @brief The licence name, written `License: <name>` in COPYRIGHT.
  fixed_string<Docs.max_text_> license_{};
  /// @brief The copyright line, in COPYRIGHT.
  fixed_string<Docs.max_text_> copyright_{};
  /// @brief The version, in PROJECT; not the version `run` prints.
  fixed_string<Docs.max_text_> version_{};
  /// @brief The source repository, in PROJECT.
  fixed_string<Docs.max_text_> source_url_{};

  /// @brief Compare two documents by their content.
  /// @return True when every field is equal.
  [[nodiscard]] constexpr auto operator==(document_spec const&) const -> bool = default;
};

namespace detail {

/// @brief Fill a list from its items; too many is a compile error.
/// @tparam List The list type.
/// @tparam Items The item types.
/// @param items The items.
/// @return The list.
template <typename List, typename... Items>
consteval auto fill_doc_list(Items... items) -> List {
  static_assert(sizeof...(Items) <= std::tuple_size_v<decltype(List::items_)>, "etcli docs: too many entries");
  List result{};
  (void)((result.items_.at(result.count_++) = std::move(items)), ...);
  return result;
}

} // namespace detail

/// @brief Declare one example.
/// @tparam Docs The documentation profile.
/// @param node The example, by designated initializer.
/// @return The example, for `examples`.
export template <doc_capacities Docs = default_doc_capacities>
[[nodiscard]] consteval auto example(std::type_identity_t<doc_example<Docs>> node) -> doc_example<Docs> {
  return node;
}

/// @brief Collect examples.
/// @tparam Docs The documentation profile.
/// @tparam Items The example types.
/// @param items The examples, from `example`.
/// @return The list, for `document_spec::examples_`. More than `max_examples_` is a compile error.
export template <doc_capacities Docs = default_doc_capacities, typename... Items>
[[nodiscard]] consteval auto examples(Items... items) -> doc_list<doc_example<Docs>, Docs.max_examples_> {
  static_assert(sizeof...(Items) <= Docs.max_examples_, "etcli docs: too many entries");
  return detail::fill_doc_list<doc_list<doc_example<Docs>, Docs.max_examples_>>(items...);
}

/// @brief Declare one exit status.
/// @tparam Docs The documentation profile.
/// @param node The status, by designated initializer.
/// @return The status, for `exit_statuses`.
export template <doc_capacities Docs = default_doc_capacities>
[[nodiscard]] consteval auto exit_status(std::type_identity_t<doc_exit_status<Docs>> node) -> doc_exit_status<Docs> {
  return node;
}

/// @brief Collect exit statuses.
/// @tparam Docs The documentation profile.
/// @tparam Items The status types.
/// @param items The statuses, from `exit_status`.
/// @return The list, for `document_spec::exit_codes_`. More than `max_exit_codes_` is a compile error.
export template <doc_capacities Docs = default_doc_capacities, typename... Items>
[[nodiscard]] consteval auto exit_statuses(Items... items) -> doc_list<doc_exit_status<Docs>, Docs.max_exit_codes_> {
  static_assert(sizeof...(Items) <= Docs.max_exit_codes_, "etcli docs: too many entries");
  return detail::fill_doc_list<doc_list<doc_exit_status<Docs>, Docs.max_exit_codes_>>(items...);
}

/// @brief Collect text entries: see also, notes, files, bugs or authors.
/// @tparam Docs The documentation profile.
/// @tparam Items String-like types.
/// @param items The entries.
/// @return The list. More than `max_entries_` is a compile error.
export template <doc_capacities Docs = default_doc_capacities, typename... Items>
[[nodiscard]] consteval auto lines(Items... items) -> doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> {
  static_assert(sizeof...(Items) <= Docs.max_entries_, "etcli docs: too many entries");
  using list = doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_>;
  list result{};
  (void)((result.items_.at(result.count_++) = fixed_string<Docs.max_text_>{items}), ...);
  return result;
}

namespace detail {

/// @brief Whether any string of a document overflowed its bound.
/// @tparam Docs The documentation profile.
/// @param spec The document.
/// @return True when a string was cut short.
template <doc_capacities Docs>
consteval auto doc_overflowed(document_spec<Docs> const& spec) -> bool {
  auto bad = spec.homepage_.overflowed() || spec.license_.overflowed() || spec.copyright_.overflowed() ||
             spec.version_.overflowed() || spec.source_url_.overflowed();
  for (std::size_t index = 0; index < spec.examples_.count_; ++index) {
    auto const& item = spec.examples_.items_.at(index);
    bad              = bad || item.title_.overflowed() || item.command_.overflowed() || item.description_.overflowed();
  }
  for (std::size_t index = 0; index < spec.exit_codes_.count_; ++index) {
    bad = bad || spec.exit_codes_.items_.at(index).description_.overflowed();
  }
  for (auto const* list : {&spec.see_also_, &spec.notes_, &spec.files_, &spec.bugs_, &spec.authors_}) {
    for (std::size_t index = 0; index < list->count_; ++index) {
      bad = bad || list->items_.at(index).overflowed();
    }
  }
  return bad;
}

/// @brief Whether a text list holds an empty entry.
/// @tparam Docs The documentation profile.
/// @param list The list.
/// @return True when some entry is empty.
template <doc_capacities Docs>
consteval auto has_empty_line(doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> const& list) -> bool {
  for (std::size_t index = 0; index < list.count_; ++index) {
    if (list.items_.at(index).empty()) {
      return true;
    }
  }
  return false;
}

/// @brief Check a document against SPEC-DOC-3, throwing the rule's name.
/// @tparam Docs The documentation profile.
/// @param spec The document.
template <doc_capacities Docs>
consteval auto check_document(document_spec<Docs> const& spec) -> void {
  if (doc_overflowed(spec)) {
    throw "etcli docs: text exceeds max_text";
  }
  for (std::size_t first = 0; first < spec.examples_.count_; ++first) {
    auto const& item = spec.examples_.items_.at(first);
    if (item.command_.empty()) {
      throw "etcli docs: an example has an empty command";
    }
    for (std::size_t second = first + 1; second < spec.examples_.count_; ++second) {
      auto const& other = spec.examples_.items_.at(second);
      if (!item.title_.empty() && item.title_ == other.title_) {
        throw "etcli docs: two examples share a title";
      }
    }
  }
  for (std::size_t first = 0; first < spec.exit_codes_.count_; ++first) {
    auto const& item = spec.exit_codes_.items_.at(first);
    if (item.description_.empty()) {
      throw "etcli docs: an exit code has an empty description";
    }
    for (std::size_t second = first + 1; second < spec.exit_codes_.count_; ++second) {
      if (item.code_ == spec.exit_codes_.items_.at(second).code_) {
        throw "etcli docs: an exit code is documented twice";
      }
    }
  }
  if (has_empty_line<Docs>(spec.see_also_) || has_empty_line<Docs>(spec.notes_) || has_empty_line<Docs>(spec.files_) ||
      has_empty_line<Docs>(spec.bugs_) || has_empty_line<Docs>(spec.authors_)) {
    throw "etcli docs: a list entry is empty";
  }
}

} // namespace detail

/// @brief One entry of a documentation table: a command's path and its document.
/// @tparam Path The command's canonical path without the root; empty for the root.
/// @tparam Docs The documentation profile.
export template <detail::path_literal Path, doc_capacities Docs = default_doc_capacities>
struct document_entry {
  /// @brief The documentation profile of the entry.
  static constexpr doc_capacities profile = Docs;

  /// @brief The document.
  document_spec<Docs> spec_;

  /// @brief The path the entry names.
  /// @return The path text.
  [[nodiscard]] static constexpr auto path() -> std::string_view {
    return Path.view();
  }
};

/// @brief Name a command by its path and give it documentation.
///
/// `document<"copy">({.examples_ = ..., .exit_codes_ = ...})`; `document<"">`
/// names the root. The content is checked here (SPEC-DOC-3): a string that does
/// not fit, an example with no command, two examples with one title, an exit
/// code with no description or documented twice, and an empty list entry are
/// compile errors.
///
/// @tparam Path The command's canonical path.
/// @tparam Docs The documentation profile.
/// @param spec The document, by designated initializer.
/// @return The entry, for `docs`.
export template <detail::path_literal Path, doc_capacities Docs = default_doc_capacities>
[[nodiscard]] consteval auto document(std::type_identity_t<document_spec<Docs>> spec) -> document_entry<Path, Docs> {
  detail::check_document(spec);
  return {spec};
}

/// @brief A documentation table: the documents of some commands of one tree.
///
/// A structural value, so it can be a template argument, and it holds no pointer:
/// the constants forms of the generators take one as a template argument.
///
/// @tparam Docs The documentation profile.
/// @tparam Count The number of documented commands.
export template <doc_capacities Docs, std::size_t Count>
struct doc_table {
  /// @brief A command's index and its document.
  struct slot {
    /// @brief Pre-order index of the command.
    std::size_t command_{npos};
    /// @brief Its document.
    document_spec<Docs> spec_{};

    /// @brief Compare two slots.
    /// @return True when the command and the document are equal.
    [[nodiscard]] constexpr auto operator==(slot const&) const -> bool = default;
  };

  /// @brief The documented commands, in declaration order.
  std::array<slot, Count> slots_{};

  /// @brief The document of a command.
  /// @param command Pre-order index of the command.
  /// @return A pointer to its document, or null when it has none.
  [[nodiscard]] constexpr auto find(std::size_t command) const -> document_spec<Docs> const* {
    for (auto const& entry : slots_) {
      if (entry.command_ == command) {
        return &entry.spec_;
      }
    }
    return nullptr;
  }

  /// @brief Compare two tables.
  /// @return True when every slot is equal.
  [[nodiscard]] constexpr auto operator==(doc_table const&) const -> bool = default;
};

/// @brief The table of a program that documents nothing beyond its tree.
export inline constexpr doc_table<default_doc_capacities, 0> no_docs{};

namespace detail {

/// @brief The command an entry's path names, or `npos`.
/// @tparam Tree The declaration tree.
/// @tparam Entry A `document_entry`.
template <auto Tree, typename Entry>
inline constexpr std::size_t document_command = command_for_path<Tree>(Entry::path());

/// @brief Whether no two entries name the same command.
/// @tparam Tree The declaration tree.
/// @tparam Entries The entries.
template <auto Tree, typename... Entries>
consteval auto distinct_documents() -> bool {
  constexpr std::array<std::size_t, sizeof...(Entries)> commands{document_command<Tree, Entries>...};
  for (std::size_t first = 0; first < commands.size(); ++first) {
    for (std::size_t second = first + 1; second < commands.size(); ++second) {
      if (commands[first] == commands[second]) {
        return false;
      }
    }
  }
  return true;
}

} // namespace detail

/// @brief Declare the documentation of a program beside its tree.
///
/// `etcli::docs<tree>(etcli::document<"copy">({...}))`. Every path must name a
/// command of the tree and no path may appear twice (SPEC-DOC-3); a command
/// without an entry has no documentation. The table changes nothing in parsing,
/// dispatch, results or help.
///
/// @tparam Tree The declaration tree the entries are checked against.
/// @tparam Docs The documentation profile of every entry.
/// @tparam Entries The entry types, deduced.
/// @param entries The entries, from `document`.
/// @return The table, for the man pages and the schema.
export template <auto Tree, doc_capacities Docs = default_doc_capacities, typename... Entries>
[[nodiscard]] consteval auto docs(Entries... entries) -> doc_table<Docs, sizeof...(Entries)> {
  static_assert(((detail::document_command<Tree, Entries> != npos) && ...), "etcli docs: the path names no command of the tree");
  static_assert(detail::distinct_documents<Tree, Entries...>(), "etcli docs: a command is named by two entries");
  static_assert(((Entries::profile == Docs) && ...), "etcli docs: every entry must use the table's documentation profile");
  doc_table<Docs, sizeof...(Entries)> table{};
  std::size_t                         slot = 0;
  (void)((table.slots_.at(slot++) = {detail::document_command<Tree, Entries>, entries.spec_}), ...);
  return table;
}

} // namespace etcli
