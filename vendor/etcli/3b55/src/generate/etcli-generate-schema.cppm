/// @file etcli-generate-schema.cppm
/// @brief `etcli.generate:schema` — the command schema as JSON (SPEC-SCHEMA-1 to -9).
///
/// A deterministic catalogue for tools that read a program's interface: compact
/// JSON on one line, identical for identical input, in etcli-zig's layout and
/// with its `schemaVersion` 1. It is not a replacement for help or man pages.
///
/// Two things differ from etcli-zig for the same tree, and both are on purpose.
/// `completion` reports what the tree declares, so a `choice` option shows its
/// candidates and a `path` argument shows `files` where etcli-zig shows `none`
/// (SPEC-SCHEMA-9); and an `unsigned_integer` has the kind `uint`.

export module etcli.generate:schema;

import etcli;
import :common;
import :docs;
import :man;
import std;

namespace etcli {

/// @brief What the schema includes (SPEC-SCHEMA-1).
export struct schema_options {
  /// @brief List each command's inherited options, marked `"source":"inherited"`, before its own.
  bool include_inherited_options_{true};
  /// @brief Include descriptions and each command's `docs`; when false every description is empty and `docs` is left out.
  bool include_docs_{true};
  /// @brief Include each option's `env` and, when set, `envBehavior`.
  bool include_environment_{true};
  /// @brief Add a nested `commandTree` beside the flat `commands` list.
  bool include_command_tree_{false};
  /// @brief List hidden commands and options too.
  bool include_hidden_{false};
  /// @brief List deprecated commands and options.
  bool include_deprecated_{true};
};

/// @brief The schema options a constant form uses when none are named.
export inline constexpr schema_options default_schema_options{};

namespace detail {

/// @brief Write a JSON string, every control character escaped (SPEC-SCHEMA-8).
/// @param sink The destination.
/// @param text The text.
constexpr auto write_json_string(text_sink& sink, std::string_view text) -> void {
  constexpr std::string_view hex = "0123456789abcdef";
  sink.write('"');
  for (char const character : text) {
    auto const code = static_cast<unsigned char>(character);
    switch (character) {
    case '"':
      sink.write("\\\"");
      break;
    case '\\':
      sink.write("\\\\");
      break;
    case '\n':
      sink.write("\\n");
      break;
    case '\r':
      sink.write("\\r");
      break;
    case '\t':
      sink.write("\\t");
      break;
    case '\b':
      sink.write("\\b");
      break;
    case '\f':
      sink.write("\\f");
      break;
    default:
      if (code < 0x20) {
        sink.write("\\u00");
        sink.write(hex[code >> 4U]);
        sink.write(hex[code & 0xFU]);
      } else {
        sink.write(character);
      }
    }
  }
  sink.write('"');
}

/// @brief Write a JSON boolean.
/// @param sink The destination.
/// @param value The value.
constexpr auto write_json_bool(text_sink& sink, bool value) -> void {
  sink.write(value ? "true" : "false");
}

/// @brief Write a floating spelling as a JSON number.
///
/// A declared floating default is checked by its spelling, which allows `.5` and
/// `5.`; JSON does not. A leading `.` gets a `0` before it and a `.` with no digit
/// after it is dropped.
///
/// @param sink The destination.
/// @param text The spelling.
constexpr auto write_json_float(text_sink& sink, std::string_view text) -> void {
  auto position = std::size_t{0};
  if (text.starts_with('-')) {
    sink.write('-');
    position = 1;
  }
  if (position < text.size() && text[position] == '.') {
    sink.write('0');
  }
  for (; position < text.size(); ++position) {
    auto const next = position + 1 < text.size() ? text[position + 1] : '\0';
    if (text[position] == '.' && (next < '0' || next > '9')) {
      continue;
    }
    sink.write(text[position]);
  }
}

/// @brief Write a declared default as a JSON value, or `null` when there is none.
/// @param sink The destination.
/// @param kind The value kind of the argument.
/// @param text The declared default; empty means none.
constexpr auto write_json_default(text_sink& sink, value_kind kind, std::string_view text) -> void {
  if (text.empty()) {
    sink.write("null");
    return;
  }
  switch (kind) {
  case value_kind::boolean:
    if (auto const flag = convert_boolean(text)) {
      write_json_bool(sink, *flag);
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
      write_unsigned(*nanoseconds, sink);
      return;
    }
    break;
  case value_kind::floating:
    write_json_float(sink, text);
    return;
  case value_kind::text:
  case value_kind::path:
  case value_kind::choice:
    break;
  }
  write_json_string(sink, text);
}

/// @brief The name the schema gives a completion kind.
/// @param kind The kind.
/// @return `none`, `values`, `files`, `directories` or `dynamic`.
constexpr auto completion_name(completion_kind kind) -> std::string_view {
  switch (kind) {
  case completion_kind::none:
    return "none";
  case completion_kind::choices:
  case completion_kind::static_values:
    return "values";
  case completion_kind::files:
    return "files";
  case completion_kind::directories:
    return "directories";
  case completion_kind::dynamic:
    return "dynamic";
  }
  return "none";
}

/// @brief Write the `completion` object of an argument.
/// @tparam Caps Capacity profile of the completion.
/// @param sink The destination.
/// @param kind The effective kind.
/// @param metadata The declared completion, for its candidates.
template <capacities Caps>
constexpr auto write_json_completion(text_sink& sink, completion_kind kind, completion<Caps> const& metadata) -> void {
  put(sink, "{\"kind\":\"", completion_name(kind), "\",\"values\":[");
  if (is_word_list(kind)) {
    for (std::size_t index = 0; index < metadata.candidates_.size(); ++index) {
      if (index > 0) {
        sink.write(',');
      }
      write_json_string(sink, metadata.candidates_[index].view());
    }
  }
  sink.write("]}");
}

/// @brief Write `{"message":...,"replacement":...}`, or `null` for a declaration that is not deprecated.
/// @tparam Caps Capacity profile of the deprecation.
/// @param sink The destination.
/// @param where The declared visibility.
/// @param note The deprecation.
template <capacities Caps>
constexpr auto write_json_deprecation(text_sink& sink, visibility where, deprecation<Caps> const& note) -> void {
  if (where != visibility::deprecated) {
    sink.write("null");
    return;
  }
  sink.write("{\"message\":");
  write_json_string(sink, note.message_.view());
  sink.write(",\"replacement\":");
  if (note.replacement_.empty()) {
    sink.write("null");
  } else {
    write_json_string(sink, note.replacement_.view());
  }
  sink.write('}');
}

/// @brief Write a JSON array of the strings of a text list.
/// @tparam Caps Capacity profile of the list.
/// @tparam Capacity The list's capacity.
/// @param sink The destination.
/// @param list The list.
template <capacities Caps, std::size_t Capacity>
constexpr auto write_json_strings(text_sink& sink, text_list<Caps, Capacity> const& list) -> void {
  sink.write('[');
  for (std::size_t index = 0; index < list.size(); ++index) {
    if (index > 0) {
      sink.write(',');
    }
    write_json_string(sink, list[index].view());
  }
  sink.write(']');
}

/// @brief Write a JSON array of the strings of a documentation list.
/// @tparam Docs The documentation profile.
/// @param sink The destination.
/// @param list The list.
template <doc_capacities Docs>
constexpr auto write_json_lines(text_sink& sink, doc_list<fixed_string<Docs.max_text_>, Docs.max_entries_> const& list) -> void {
  sink.write('[');
  for (std::size_t index = 0; index < list.count_; ++index) {
    if (index > 0) {
      sink.write(',');
    }
    write_json_string(sink, list.items_.at(index).view());
  }
  sink.write(']');
}

/// @brief Write the `docs` object of a command; an undocumented one gets empty fields.
/// @tparam Docs The documentation profile.
/// @param sink The destination.
/// @param document The document, or null.
template <doc_capacities Docs>
constexpr auto write_json_docs(text_sink& sink, document_spec<Docs> const* document) -> void {
  document_spec<Docs> const* const fallback = document;
  sink.write("{\"examples\":[");
  if (fallback != nullptr) {
    for (std::size_t index = 0; index < fallback->examples_.count_; ++index) {
      auto const& example = fallback->examples_.items_.at(index);
      if (index > 0) {
        sink.write(',');
      }
      sink.write("{\"title\":");
      write_json_string(sink, example.title_.view());
      sink.write(",\"command\":");
      write_json_string(sink, example.command_.view());
      sink.write(",\"description\":");
      write_json_string(sink, example.description_.view());
      sink.write('}');
    }
  }
  sink.write("],\"exitCodes\":[");
  if (fallback != nullptr) {
    for (std::size_t index = 0; index < fallback->exit_codes_.count_; ++index) {
      if (index > 0) {
        sink.write(',');
      }
      sink.write("{\"code\":");
      write_unsigned(fallback->exit_codes_.items_.at(index).code_, sink);
      sink.write(",\"description\":");
      write_json_string(sink, fallback->exit_codes_.items_.at(index).description_.view());
      sink.write('}');
    }
  }
  sink.write("],\"notes\":");
  if (fallback != nullptr) {
    write_json_lines<Docs>(sink, fallback->notes_);
  } else {
    sink.write("[]");
  }
  sink.write(",\"seeAlso\":");
  if (fallback != nullptr) {
    write_json_lines<Docs>(sink, fallback->see_also_);
  } else {
    sink.write("[]");
  }
  sink.write(",\"files\":");
  if (fallback != nullptr) {
    write_json_lines<Docs>(sink, fallback->files_);
  } else {
    sink.write("[]");
  }
  sink.write(",\"bugs\":");
  if (fallback != nullptr) {
    write_json_lines<Docs>(sink, fallback->bugs_);
  } else {
    sink.write("[]");
  }
  sink.write(",\"authors\":");
  if (fallback != nullptr) {
    write_json_lines<Docs>(sink, fallback->authors_);
  } else {
    sink.write("[]");
  }
  auto const field = [&](std::string_view name, auto const& text) {
    put(sink, ",\"", name, "\":");
    write_json_string(sink, text.view());
  };
  if (fallback != nullptr) {
    field("homepage", fallback->homepage_);
    field("license", fallback->license_);
    field("copyright", fallback->copyright_);
    field("version", fallback->version_);
    field("sourceUrl", fallback->source_url_);
  } else {
    sink.write(",\"homepage\":\"\",\"license\":\"\",\"copyright\":\"\",\"version\":\"\",\"sourceUrl\":\"\"");
  }
  sink.write('}');
}

/// @brief Write one option of a command's `flags`.
/// @tparam Caps Capacity profile of the option.
/// @param sink The destination.
/// @param option The option.
/// @param inherited Whether the command inherits it.
/// @param options What the schema includes.
template <capacities Caps>
constexpr auto write_json_option(text_sink& sink, option_node<Caps> const& option, bool inherited, schema_options const& options)
    -> void {
  auto const action = effective_action(option);
  sink.write("{\"long\":");
  write_json_string(sink, option.long_name_.view());
  sink.write(",\"aliases\":");
  write_json_strings(sink, option.aliases_);
  sink.write(",\"hidden\":");
  write_json_bool(sink, option.visibility_ == visibility::hidden);
  sink.write(",\"deprecated\":");
  write_json_deprecation(sink, option.visibility_, option.deprecation_);
  sink.write(",\"short\":");
  if (option.short_name_ == no_short_name) {
    sink.write("null");
  } else {
    write_json_string(sink, std::string_view{&option.short_name_, 1});
  }
  put(sink, ",\"kind\":\"", kind_name(option.value_), "\",\"choices\":");
  if (option.value_ == value_kind::choice) {
    write_json_strings(sink, option.completion_.candidates_);
  } else {
    sink.write("[]");
  }
  sink.write(",\"list\":");
  write_json_bool(sink, action == option_action::append);
  sink.write(",\"count\":");
  write_json_bool(sink, action == option_action::count);
  sink.write(",\"required\":");
  write_json_bool(sink, option.required_);
  put(sink, ",\"source\":\"", inherited ? "inherited" : "local", "\",\"valueName\":");
  if (!option.value_name_.empty()) {
    write_json_string(sink, option.value_name_.view());
  } else {
    write_json_string(sink, takes_value(option) ? kind_placeholder(option.value_) : std::string_view{});
  }
  sink.write(",\"default\":");
  write_json_default(sink, option.value_, option.default_value_.view());
  sink.write(",\"description\":");
  write_json_string(sink, options.include_docs_ ? option.description_.view() : std::string_view{});
  sink.write(",\"completion\":");
  write_json_completion(sink, effective_kind(option), option.completion_);
  if (options.include_environment_) {
    sink.write(",\"env\":");
    if (option.environment_.empty()) {
      sink.write("null");
    } else {
      write_json_string(sink, option.environment_.view());
      sink.write(",\"envBehavior\":\"cli-run-fallback\"");
    }
  }
  sink.write('}');
}

/// @brief Write the fields of one command, without the braces.
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param document The command's document, or null.
/// @param sink The destination.
/// @param options What the schema includes.
template <capacities Caps, doc_capacities Docs>
constexpr auto write_json_command_fields(command_tree<Caps> const& tree, std::size_t command, document_spec<Docs> const* document,
                                         text_sink& sink, schema_options const& options) -> void {
  auto const  what = listing{.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
  auto const& node = tree.nodes_.at(command);
  sink.write("\"name\":");
  write_json_string(sink, node.name_.view());
  sink.write(",\"aliases\":");
  write_json_strings(sink, node.aliases_);
  sink.write(",\"hidden\":");
  write_json_bool(sink, node.visibility_ == visibility::hidden);
  sink.write(",\"deprecated\":");
  write_json_deprecation(sink, node.visibility_, node.deprecation_);
  sink.write(",\"path\":[");
  {
    auto const path = chain_to(tree, command);
    for (std::size_t index = 1; index < path.count_; ++index) {
      if (index > 1) {
        sink.write(',');
      }
      write_json_string(sink, tree.nodes_.at(path.nodes_.at(index)).name_.view());
    }
  }
  // Names are identifiers, so the joined command needs no escaping.
  sink.write("],\"command\":\"");
  write_names(tree, command, sink, " ", true);
  sink.write("\",\"summary\":");
  write_json_string(sink, options.include_docs_ ? node.summary_.view() : std::string_view{});
  sink.write(",\"description\":");
  write_json_string(sink, options.include_docs_ ? (node.description_.empty() ? node.summary_.view() : node.description_.view())
                                                : std::string_view{});
  sink.write(",\"subcommands\":[");
  {
    auto first = true;
    for (std::size_t index = 0; index < tree.count_; ++index) {
      auto const& child = tree.nodes_.at(index);
      if (child.parent_ != command || !is_listed(child.visibility_, what)) {
        continue;
      }
      if (!first) {
        sink.write(',');
      }
      first = false;
      write_json_string(sink, child.name_.view());
    }
  }
  sink.write("],\"flags\":[");
  {
    auto first = true;
    for_each_option(tree, command, options.include_inherited_options_, what, [&](auto const& option, bool inherited) {
      if (!first) {
        sink.write(',');
      }
      first = false;
      write_json_option(sink, option, inherited, options);
    });
  }
  sink.write("],\"flagGroups\":[");
  {
    auto first = true;
    for (std::size_t index = 0; index < node.constraint_count_; ++index) {
      auto const& group = node.constraints_.at(index);
      if (!group_listed(tree, command, group, options.include_inherited_options_, what)) {
        continue;
      }
      if (!first) {
        sink.write(',');
      }
      first = false;
      sink.write("{\"name\":");
      write_json_string(sink, group.name_.view());
      sink.write(",\"mode\":");
      switch (group.kind_) {
      case constraint_kind::mutual_exclusion:
        write_json_string(sink, "mutually_exclusive");
        break;
      case constraint_kind::at_least_one:
        write_json_string(sink, "required_one");
        break;
      case constraint_kind::exactly_one:
        write_json_string(sink, "required_exactly_one");
        break;
      }
      sink.write(",\"flags\":");
      write_json_strings(sink, group.members_);
      sink.write(",\"description\":\"\"}");
    }
  }
  sink.write("],\"positionals\":[");
  for (std::size_t index = 0; index < node.positional_count_; ++index) {
    auto const& positional = node.positionals_.at(index);
    if (index > 0) {
      sink.write(',');
    }
    sink.write("{\"name\":");
    write_json_string(sink, positional.name_.view());
    put(sink, ",\"kind\":\"", kind_name(positional.value_), "\",\"required\":");
    write_json_bool(sink, positional.required_);
    sink.write(",\"default\":");
    write_json_default(sink, positional.value_, positional.default_value_.view());
    sink.write(",\"description\":");
    write_json_string(sink, options.include_docs_ ? positional.description_.view() : std::string_view{});
    sink.write(",\"completion\":");
    auto const kind = positional.completion_.kind_ == completion_kind::none && positional.value_ == value_kind::path
                          ? completion_kind::files
                          : positional.completion_.kind_;
    write_json_completion(sink, kind, positional.completion_);
    sink.write('}');
  }
  sink.write(']');
  if (options.include_docs_) {
    sink.write(",\"docs\":");
    write_json_docs<Docs>(sink, document);
  }
}

/// @brief Write the nested node of a command and its listed children.
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile.
/// @tparam Count The number of documented commands.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param docs The documentation table.
/// @param sink The destination.
/// @param options What the schema includes.
template <capacities Caps, doc_capacities Docs, std::size_t Count>
constexpr auto write_json_tree_node(command_tree<Caps> const& tree, std::size_t command, doc_table<Docs, Count> const& docs,
                                    text_sink& sink, schema_options const& options) -> void {
  auto const what = listing{.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
  sink.write('{');
  write_json_command_fields<Caps, Docs>(tree, command, docs.find(command), sink, options);
  sink.write(",\"children\":[");
  auto first = true;
  for (std::size_t index = 0; index < tree.count_; ++index) {
    auto const& child = tree.nodes_.at(index);
    if (child.parent_ != command || !is_listed(child.visibility_, what)) {
      continue;
    }
    if (!first) {
      sink.write(',');
    }
    first = false;
    write_json_tree_node(tree, index, docs, sink, options);
  }
  sink.write("]}");
}

} // namespace detail

/// @brief Write the command schema of a tree (SPEC-SCHEMA-1).
///
/// `{"schemaVersion":1,"layout":"flat","root":"<name>","commands":[...]}`, with
/// `"commandTree":{...}` after it when `include_command_tree_` is set. `commands`
/// holds the root and then every listed descendant, depth first. A sink too small
/// keeps counting, so `required_` is the size the whole schema needs.
///
/// @tparam Caps Capacity profile of the tree.
/// @tparam Docs The documentation profile of the table.
/// @tparam Count The number of documented commands in the table.
/// @param tree The declaration tree.
/// @param docs The documentation table, or `etcli::no_docs`.
/// @param sink The destination.
/// @param options What the schema includes.
/// @return What was written, what was required, and whether it truncated.
export template <capacities Caps, doc_capacities Docs, std::size_t Count>
constexpr auto schema_json(command_tree<Caps> const& tree, doc_table<Docs, Count> const& docs, text_sink& sink,
                           schema_options const& options = {}) -> render_result {
  if (tree.count_ == 0) {
    return sink.result();
  }
  auto const what = detail::listing{.hidden_ = options.include_hidden_, .deprecated_ = options.include_deprecated_};
  sink.write("{\"schemaVersion\":1,\"layout\":\"flat\",\"root\":");
  detail::write_json_string(sink, tree.nodes_.at(0).name_.view());
  sink.write(",\"commands\":[");
  auto first = true;
  for (std::size_t command = 0; command < tree.count_; ++command) {
    if (!detail::command_listed(tree, command, what)) {
      continue;
    }
    if (!first) {
      sink.write(',');
    }
    first = false;
    sink.write('{');
    detail::write_json_command_fields<Caps, Docs>(tree, command, docs.find(command), sink, options);
    sink.write('}');
  }
  sink.write(']');
  if (options.include_command_tree_) {
    sink.write(",\"commandTree\":");
    detail::write_json_tree_node(tree, 0, docs, sink, options);
  }
  sink.write('}');
  return sink.result();
}

/// @brief The schema as a constant, sized at compile time (SPEC-GEN-1).
///
/// `constexpr auto schema = etcli::schema_json<tree>();`.
///
/// @tparam Tree The declaration tree.
/// @tparam Docs The documentation table; default `etcli::no_docs`.
/// @tparam Options What the schema includes.
/// @return The schema.
export template <auto Tree, auto const& Docs = no_docs, schema_options const& Options = default_schema_options>
[[nodiscard]] consteval auto schema_json() {
  return detail::make_generated<decltype([](text_sink& sink) { return schema_json(Tree, Docs, sink, Options); })>();
}

} // namespace etcli
