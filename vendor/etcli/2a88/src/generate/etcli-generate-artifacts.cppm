/// @file etcli-generate-artifacts.cppm
/// @brief `etcli.generate:artifacts` — each generated output with its file name and
/// a hint where it is usually installed.
///
/// An artifact is a name, the data and some advice. The library writes no file:
/// creating a directory, writing, compressing and installing are the program's or
/// its packager's, for example from a hidden command of its own. Only
/// the constant forms make artifacts, because an artifact holds views and the only
/// storage a library that never allocates can hand out for them is its own static
/// storage: each artifact points into a `generated<N>` constant.

export module etcli.generate:artifacts;

import etcli;
import :common;
import :docs;
import :completion;
import :man;
import :schema;
import std;

namespace etcli {

/// @brief The kind of file an artifact holds.
export enum class artifact_category {
  unknown,         ///< No kind.
  man_page,        ///< A `man(7)` page.
  bash_completion, ///< A bash completion script.
  zsh_completion,  ///< A zsh completion script.
  fish_completion, ///< A fish completion script.
  schema_json      ///< The command schema.
};

/// @brief One generated file for packaging: its name, its contents and advice on where it is installed.
export struct artifact {
  /// @brief The file name without a directory, such as `tool.1` or `_tool`.
  std::string_view name_{};
  /// @brief The contents; static storage.
  std::string_view data_{};
  /// @brief What kind of file it is.
  artifact_category category_{artifact_category::unknown};
  /// @brief The install directory relative to a prefix, such as `share/man/man1`; advice only.
  std::string_view destination_hint_{};

  /// @brief Compare two artifacts by name, data, category and hint.
  /// @return True when every field is equal.
  [[nodiscard]] constexpr auto operator==(artifact const&) const -> bool = default;
};

/// @brief The conventional install directory for a category, relative to a prefix.
///
/// Advice only: nothing installs a file.
///
/// @param category The category.
/// @return `share/man/man1`, `share/bash-completion/completions`,
///         `share/zsh/site-functions`, `share/fish/vendor_completions.d` or
///         `share/doc/schemas`; empty for `unknown`.
export [[nodiscard]] constexpr auto destination_hint(artifact_category category) -> std::string_view {
  switch (category) {
  case artifact_category::man_page:
    return "share/man/man1";
  case artifact_category::bash_completion:
    return "share/bash-completion/completions";
  case artifact_category::zsh_completion:
    return "share/zsh/site-functions";
  case artifact_category::fish_completion:
    return "share/fish/vendor_completions.d";
  case artifact_category::schema_json:
    return "share/doc/schemas";
  case artifact_category::unknown:
    break;
  }
  return {};
}

namespace detail {

/// @brief The category of a shell's completion script.
/// @param which The shell.
/// @return The category.
constexpr auto completion_category(shell which) -> artifact_category {
  switch (which) {
  case shell::bash:
    return artifact_category::bash_completion;
  case shell::zsh:
    return artifact_category::zsh_completion;
  case shell::fish:
    return artifact_category::fish_completion;
  }
  return artifact_category::unknown;
}

/// @brief One man page as a constant. A function, not a variable: a lambda inside a
///        variable template's initializer is a TU-local entity of the interface.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's pre-order index.
/// @tparam Docs The documentation table.
/// @tparam Options How the page is drawn.
template <auto const& Tree, std::size_t Command, auto const& Docs, man_options const& Options>
consteval auto make_man_page() {
  return make_generated<decltype([](text_sink& sink) { return man_page(Tree, Command, Docs, sink, Options); })>();
}

/// @brief The static storage of one man page.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's pre-order index.
/// @tparam Docs The documentation table.
/// @tparam Options How the page is drawn.
template <auto const& Tree, std::size_t Command, auto const& Docs, man_options const& Options>
inline constexpr auto man_page_storage = make_man_page<Tree, Command, Docs, Options>();

/// @brief A man page's file name as a constant: its name and `.1`.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's pre-order index.
template <auto const& Tree, std::size_t Command>
consteval auto make_man_file_name() {
  return make_generated<decltype([](text_sink& sink) {
    man_page_name(Tree, Command, sink);
    sink.write(".1");
    return sink.result();
  })>();
}

/// @brief The static storage of one man page's file name.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's pre-order index.
template <auto const& Tree, std::size_t Command>
inline constexpr auto man_page_file_name = make_man_file_name<Tree, Command>();

/// @brief The static storage of a completion script.
/// @tparam Shell The shell.
/// @tparam Tree The declaration tree.
/// @tparam Options What to list.
template <shell Shell, auto const& Tree, completion_options const& Options>
inline constexpr auto completion_storage = completion_script<Shell, Tree, Options>();

/// @brief A completion script's file name as a constant.
/// @tparam Shell The shell.
/// @tparam Tree The declaration tree.
template <shell Shell, auto const& Tree>
consteval auto make_completion_file_name() {
  return make_generated<decltype([](text_sink& sink) {
    auto const root = Tree.nodes_[0].name_.view();
    switch (Shell) {
    case shell::bash:
      put(sink, root, ".bash");
      break;
    case shell::zsh:
      put(sink, "_", root);
      break;
    case shell::fish:
      put(sink, root, ".fish");
      break;
    }
    return sink.result();
  })>();
}

/// @brief The static storage of a completion script's file name.
/// @tparam Shell The shell.
/// @tparam Tree The declaration tree.
template <shell Shell, auto const& Tree>
inline constexpr auto completion_file_name = make_completion_file_name<Shell, Tree>();

/// @brief The static storage of the schema.
/// @tparam Tree The declaration tree.
/// @tparam Docs The documentation table.
/// @tparam Options What the schema includes.
template <auto const& Tree, auto const& Docs, schema_options const& Options>
inline constexpr auto schema_storage = schema_json<Tree, Docs, Options>();

/// @brief The schema's file name as a constant.
/// @tparam Tree The declaration tree.
template <auto const& Tree>
consteval auto make_schema_file_name() {
  return make_generated<decltype([](text_sink& sink) {
    put(sink, Tree.nodes_[0].name_.view(), ".schema.json");
    return sink.result();
  })>();
}

/// @brief The static storage of the schema's file name.
/// @tparam Tree The declaration tree.
template <auto const& Tree>
inline constexpr auto schema_file_name = make_schema_file_name<Tree>();

/// @brief The artifact of a command's man page.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's pre-order index.
/// @tparam Docs The documentation table.
/// @tparam Options How the page is drawn.
template <auto const& Tree, std::size_t Command, auto const& Docs, man_options const& Options>
consteval auto man_artifact() -> artifact {
  return {.name_             = man_page_file_name<Tree, Command>.view(),
          .data_             = man_page_storage<Tree, Command, Docs, Options>.view(),
          .category_         = artifact_category::man_page,
          .destination_hint_ = destination_hint(artifact_category::man_page)};
}

/// @brief The artifacts of the listed commands' man pages, depth first.
/// @tparam Tree The declaration tree.
/// @tparam Docs The documentation table.
/// @tparam Options How the pages are drawn.
/// @tparam Ordinals The page numbers.
template <auto const& Tree, auto const& Docs, man_options const& Options, std::size_t... Ordinals>
consteval auto man_artifacts(std::index_sequence<Ordinals...>) -> std::array<artifact, sizeof...(Ordinals)> {
  return {man_artifact<Tree, man_page_command(Tree, Ordinals, Options), Docs, Options>()...};
}

} // namespace detail

/// @brief The artifact of one command's man page.
///
/// Named `<page name>.1` and hinted `share/man/man1` whatever `section_` is.
///
/// @tparam Tree The declaration tree.
/// @tparam Path The command's canonical path without the root.
/// @tparam Docs The documentation table; default `etcli::no_docs`.
/// @tparam Options How the page is drawn.
/// @return The artifact; its views point into static storage.
export template <auto const& Tree, detail::path_literal Path, auto const& Docs = no_docs,
                 man_options const& Options = default_man_options>
[[nodiscard]] consteval auto man_page_artifact() -> artifact {
  constexpr auto command = detail::command_for_path<Tree>(Path.view());
  static_assert(command != npos, "etcli generate: the path names no command of the tree");
  return detail::man_artifact<Tree, command, Docs, Options>();
}

/// @brief The artifacts of the root's man page and of every listed descendant's, depth first.
/// @tparam Tree The declaration tree.
/// @tparam Docs The documentation table; default `etcli::no_docs`.
/// @tparam Options How the pages are drawn.
/// @return One artifact per page, in the order `man_pages` writes them.
export template <auto const& Tree, auto const& Docs = no_docs, man_options const& Options = default_man_options>
[[nodiscard]] consteval auto man_page_artifacts() {
  return detail::man_artifacts<Tree, Docs, Options>(std::make_index_sequence<man_page_count(Tree, Options)>{});
}

/// @brief The artifact of a shell's completion script.
///
/// Named `<root>.bash`, `_<root>` or `<root>.fish`.
///
/// @tparam Shell The shell.
/// @tparam Tree The declaration tree.
/// @tparam Options What to list.
/// @return The artifact; its views point into static storage.
export template <shell Shell, auto const& Tree, completion_options const& Options = default_completion_options>
[[nodiscard]] consteval auto completion_artifact() -> artifact {
  auto const category = detail::completion_category(Shell);
  return {.name_             = detail::completion_file_name<Shell, Tree>.view(),
          .data_             = detail::completion_storage<Shell, Tree, Options>.view(),
          .category_         = category,
          .destination_hint_ = destination_hint(category)};
}

/// @brief The artifact of the command schema, named `<root>.schema.json`.
/// @tparam Tree The declaration tree.
/// @tparam Docs The documentation table; default `etcli::no_docs`.
/// @tparam Options What the schema includes.
/// @return The artifact; its views point into static storage.
export template <auto const& Tree, auto const& Docs = no_docs, schema_options const& Options = default_schema_options>
[[nodiscard]] consteval auto schema_artifact() -> artifact {
  return {.name_             = detail::schema_file_name<Tree>.view(),
          .data_             = detail::schema_storage<Tree, Docs, Options>.view(),
          .category_         = artifact_category::schema_json,
          .destination_hint_ = destination_hint(artifact_category::schema_json)};
}

} // namespace etcli
