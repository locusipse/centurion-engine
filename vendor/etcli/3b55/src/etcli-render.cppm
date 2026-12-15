/// @file etcli-render.cppm
/// @brief `etcli:render` — help text and parse diagnostics into caller storage.
///
/// The last stage of the pipeline, and the one where an allocation-free
/// library is most often quietly abandoned: rendering is where a `std::string`
/// return type feels natural and costs nothing visible. ADR 0002 names
/// "help/diagnostic rendering" explicitly in its scope for exactly that
/// reason, so everything here writes into a caller-owned `std::span<char>`
/// through `text_sink` and returns a structured `render_result`.
///
/// Two properties follow from that choice, both deliberate:
///
///   * **Truncation is reported, never silent.** A sink that runs out keeps
///     the bytes it could take, sets `truncated_`, and — crucially — goes on
///     counting what it *would* have needed. Help text that quietly loses its
///     last three options is worse than no help text, because it looks
///     correct.
///   * **Measurement is just rendering into nothing.** Because the sink keeps
///     counting past its capacity, `render_help` into a zero-length span
///     returns the exact byte count required, with no allocation and no second
///     code path that could disagree with the first. A caller who needs an
///     exact buffer measures, then renders.
///
/// Everything is `constexpr` rather than `consteval`: help is normally
/// rendered at runtime from real argv, but keeping it constant-evaluable means
/// the tests assert on exact expected output with `static_assert`, which is
/// how the layout below is actually pinned down.

export module etcli:render;

import :names;
import :declaration;
import :parse_errors;
import std;

namespace etcli {

/// @brief The outcome of a render into caller-owned storage.
export struct render_result {
  /// @brief Bytes actually written into the sink.
  std::size_t size_{};

  /// @brief Bytes the complete output required, whether or not they fit.
  ///
  /// Always the full length, so a zero-capacity render is a measurement. When
  /// `truncated_` is false this equals @ref size_.
  std::size_t required_{};

  /// @brief Whether the sink ran out before the output was complete.
  bool truncated_{};

  /// @brief Compare two results field by field.
  /// @param other The result to compare against.
  /// @return True when size, requirement, and truncation all match.
  [[nodiscard]] constexpr auto operator==(render_result const& other) const -> bool = default;
};

/// @brief A bounded, non-owning character sink over caller storage.
///
/// Writes never allocate and never overrun. Past capacity the sink stops
/// storing but keeps counting, which is what makes `render_result`::required_
/// a usable buffer size rather than a lower bound.
export class text_sink {
public:
  /// @brief Construct a sink over caller-owned storage.
  /// @param buffer The destination; may be empty, which makes this a measurer.
  constexpr explicit text_sink(std::span<char> buffer) : _buffer{buffer} {
  }

  /// @brief Append text, storing what fits.
  /// @param text The characters to append.
  /// @return True when every character was stored.
  constexpr auto write(std::string_view text) -> bool {
    auto stored = true;
    for (char const character : text) {
      stored = write(character) && stored;
    }
    return stored;
  }

  /// @brief Append one character, if it fits.
  /// @param character The character to append.
  /// @return True when the character was stored.
  constexpr auto write(char character) -> bool {
    ++_required;
    if (_size >= _buffer.size()) {
      _truncated = true;
      return false;
    }
    _buffer[_size++] = character;
    return true;
  }

  /// @brief Append the same character several times.
  /// @param character The character to repeat.
  /// @param count How many times to append it.
  /// @return True when every repetition was stored.
  constexpr auto fill(char character, std::size_t count) -> bool {
    auto stored = true;
    for (std::size_t index = 0; index < count; ++index) {
      stored = write(character) && stored;
    }
    return stored;
  }

  /// @brief View what was actually stored.
  /// @return A view over the stored prefix, valid while the buffer is.
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {_buffer.data(), _size};
  }

  /// @brief The render outcome so far.
  /// @return Bytes stored, bytes required, and whether truncation occurred.
  [[nodiscard]] constexpr auto result() const -> render_result {
    return {.size_ = _size, .required_ = _required, .truncated_ = _truncated};
  }

  /// @brief Whether the sink has run out of storage.
  /// @return True once any write was dropped.
  [[nodiscard]] constexpr auto truncated() const -> bool {
    return _truncated;
  }

private:
  std::span<char> _buffer;
  std::size_t     _size{};
  std::size_t     _required{};
  bool            _truncated{};
};

/// @brief What a renderer writes into: anything that stores text and reports
/// what it took.
///
/// `text_sink` is the one the library ships. The concept exists so that a
/// caller who must not truncate (the runner writing an error line whose token
/// can be as long as `argv` allows) can pass a sink that forwards what it
/// receives instead of storing it; `render_parse_error` accepts any such sink.
/// Help rendering stays on `text_sink`, whose size is known from the tree.
export template <typename Sink>
concept character_sink = requires(Sink& sink, std::string_view text, char character) {
  { sink.write(text) } -> std::convertible_to<bool>;
  { sink.write(character) } -> std::convertible_to<bool>;
  { sink.result() } -> std::same_as<render_result>;
};

static_assert(character_sink<text_sink>);

/// @brief How `render_help` draws a page.
///
/// A plain value, so a caller states what it wants with a designated
/// initializer: `render_options{.color_ = true}`.
export struct render_options {
  /// @brief Wrap section headers in bold and command and option names in cyan
  /// (SPEC-RENDER-10). Padding is computed from the uncoloured text, so with the
  /// escape sequences removed the page is the plain one.
  bool color_{false};

  /// @brief Compare two option sets field by field.
  /// @return True when every field is equal.
  [[nodiscard]] constexpr auto operator==(render_options const&) const -> bool = default;
};

namespace detail {

/// @brief The escape sequence that starts bold text.
inline constexpr std::string_view ansi_bold = "\x1b[1m";
/// @brief The escape sequence that starts cyan text.
inline constexpr std::string_view ansi_cyan = "\x1b[36m";
/// @brief The escape sequence that ends a styled run.
inline constexpr std::string_view ansi_reset = "\x1b[0m";

/// @brief Write a section header, bold when colour is on.
/// @param sink The destination.
/// @param color Whether to wrap the header in escape sequences.
/// @param header The header text, colon included.
constexpr auto write_header(text_sink& sink, bool color, std::string_view header) -> void {
  if (color) {
    sink.write(ansi_bold);
  }
  sink.write(header);
  if (color) {
    sink.write(ansi_reset);
  }
}

/// @brief Start a cyan run when colour is on.
/// @param sink The destination.
/// @param color Whether colour is on.
constexpr auto begin_name(text_sink& sink, bool color) -> void {
  if (color) {
    sink.write(ansi_cyan);
  }
}

/// @brief End a cyan run when colour is on.
/// @param sink The destination.
/// @param color Whether colour is on.
constexpr auto end_name(text_sink& sink, bool color) -> void {
  if (color) {
    sink.write(ansi_reset);
  }
}

/// @brief The operand placeholder shown for a value-bearing argument.
/// @param value The value category.
/// @return A metavariable such as `int`, or an empty view for a boolean flag.
///
/// A boolean takes no operand, so it gets no placeholder; anything else shows
/// what it expects. The names are the ones a reader of a command line already
/// knows, not the library's enumerator spellings.
constexpr auto value_placeholder(value_kind value) -> std::string_view {
  switch (value) {
  case value_kind::boolean:
    return {};
  case value_kind::signed_integer:
    return "int";
  case value_kind::unsigned_integer:
    return "uint";
  case value_kind::floating:
    return "float";
  case value_kind::duration:
    return "duration";
  case value_kind::text:
    return "text";
  case value_kind::path:
    return "path";
  case value_kind::choice:
    return "choice";
  }
  return {};
}

/// @brief Render an option's operand: its declared value name, else its choice
///        set when declared, else its kind's placeholder.
/// @tparam Caps Capacity profile of the declaration.
/// @param option The option being rendered.
/// @param sink The destination.
///
/// A declared choice set is rendered as its candidates (`<json|text>`) rather
/// than as the word "choice": the closed set is the single most useful thing
/// help text can tell someone about that option, and it is already in the
/// declaration. A declared `value_name_` replaces the placeholder (SPEC-OPT-14).
template <capacities Caps>
constexpr auto write_operand(option_node<Caps> const& option, text_sink& sink) -> void {
  if (!option.value_name_.empty()) {
    sink.write(" <");
    sink.write(option.value_name_.view());
    sink.write('>');
    return;
  }
  if (option.value_ == value_kind::boolean) {
    // A boolean flag takes no operand. A boolean option that says `set` takes one
    // (`--verbose true`), and help says so rather than suggest a flag.
    if (effective_action(option) == option_action::set) {
      sink.write(" <bool>");
    }
    return;
  }
  sink.write(" <");
  if (option.completion_.kind_ == completion_kind::choices && option.completion_.candidates_.size() > 0) {
    for (std::size_t index = 0; index < option.completion_.candidates_.size(); ++index) {
      if (index > 0) {
        sink.write('|');
      }
      sink.write(option.completion_.candidates_.items_.at(index).view());
    }
  } else {
    sink.write(value_placeholder(option.value_));
  }
  sink.write('>');
}

/// @brief Measure the label column width an option would occupy.
/// @tparam Caps Capacity profile of the declaration.
/// @param option The option to measure.
/// @return The rendered label width, in characters.
///
/// Measured by rendering into a zero-length sink rather than by a parallel
/// arithmetic formula. A formula would be faster and would drift: every change
/// to the label layout would have to be mirrored here, and a mismatch shows up
/// only as subtly ragged columns that no test asserts on.
template <capacities Caps>
constexpr auto option_label_width(option_node<Caps> const& option) -> std::size_t;

/// @brief Render one option's label (`-v, --verbose <text>`).
/// @tparam Caps Capacity profile of the declaration.
/// @param option The option to render.
/// @param sink The destination.
/// @param color Whether the spellings are wrapped in cyan; the operand never is.
template <capacities Caps>
constexpr auto write_option_label(option_node<Caps> const& option, text_sink& sink, bool color = false) -> void {
  // The names are the coloured part, the spellings a reader types, `-x, ` among
  // them. The padding that stands in for a missing short form is not.
  if (option.short_name_ != no_short_name) {
    begin_name(sink, color);
    sink.write('-');
    sink.write(option.short_name_);
    sink.write(", ");
  } else {
    // Four spaces so long-only options line up with the ones that have a short
    // form, instead of starting two characters to their left.
    sink.fill(' ', 4);
    begin_name(sink, color);
  }
  sink.write(option.long_name_.view());
  // Alternate spellings the parser accepts. Omitting them from help means a
  // caller can type something the CLI understands and never be told it exists,
  // which is the declaration and the documentation disagreeing.
  for (std::size_t index = 0; index < option.aliases_.size(); ++index) {
    sink.write(", ");
    sink.write(option.aliases_.items_.at(index).view());
  }
  // The generated negation, where the parser accepts one: only a negatable
  // option takes `--no-<name>`, so only it lists the spelling.
  if (option.negatable_ && option.long_name_.view().starts_with("--")) {
    sink.write(", --no-");
    sink.write(option.long_name_.view().substr(2));
  }
  end_name(sink, color);
  write_operand(option, sink);
}

/// @brief Render a command's name followed by any alternate spellings.
/// @tparam Caps Capacity profile of the declaration.
/// @param command The command to render.
/// @param sink The destination.
/// @param color Whether the name and aliases are wrapped in cyan.
template <capacities Caps>
constexpr auto write_command_label(command_node<Caps> const& command, text_sink& sink, bool color = false) -> void {
  begin_name(sink, color);
  sink.write(command.name_.view());
  for (std::size_t index = 0; index < command.aliases_.size(); ++index) {
    sink.write(", ");
    sink.write(command.aliases_.items_.at(index).view());
  }
  end_name(sink, color);
}

/// @brief Measure the label column width a command would occupy.
/// @tparam Caps Capacity profile of the declaration.
/// @param command The command to measure.
/// @return The rendered label width, in characters.
template <capacities Caps>
constexpr auto command_label_width(command_node<Caps> const& command) -> std::size_t {
  text_sink measure{std::span<char>{}};
  write_command_label(command, measure);
  return measure.result().required_;
}

/// @brief The phrase describing what a constraint group requires.
/// @param kind The constraint relationship.
/// @return A phrase reading naturally before a list of option names.
constexpr auto constraint_phrase(constraint_kind kind) -> std::string_view {
  switch (kind) {
  case constraint_kind::mutual_exclusion:
    return "at most one of";
  case constraint_kind::at_least_one:
    return "at least one of";
  case constraint_kind::exactly_one:
    return "exactly one of";
  }
  return {};
}

template <capacities Caps>
constexpr auto option_label_width(option_node<Caps> const& option) -> std::size_t {
  text_sink measure{std::span<char>{}};
  write_option_label(option, measure);
  return measure.result().required_;
}

/// @brief Whether a declaration appears in generated surfaces.
/// @param where The declared visibility.
/// @return True unless the declaration is hidden.
constexpr auto shown(visibility where) -> bool {
  return where != visibility::hidden;
}

/// @brief Whether a command has a child that help lists.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree.
/// @param command Pre-order index of the parent.
/// @return True when at least one direct child is not hidden.
///
/// Decides ` <command>` in a usage line: a command whose children are all hidden
/// has none a reader could type from help (SPEC-RENDER-2).
template <capacities Caps>
constexpr auto has_shown_child(command_tree<Caps> const& tree, std::size_t command) -> bool {
  for (std::size_t index = 0; index < tree.count_; ++index) {
    if (tree.nodes_.at(index).parent_ == command && shown(tree.nodes_.at(index).visibility_)) {
      return true;
    }
  }
  return false;
}

/// @brief What follows a description in a help line.
///
/// A plain value so one writer serves options, positionals and commands. The
/// order the line writes them in is the order a reader needs them: whether the
/// argument must be supplied, whether it is going away, what it holds when left
/// out, and where else it can come from.
struct annotations {
  /// @brief The text before the annotations.
  std::string_view description_{};
  /// @brief Whether `(required)` is written.
  bool required_{false};
  /// @brief Whether a deprecation is written.
  bool deprecated_{false};
  /// @brief What to use instead; written after `use` when not empty.
  std::string_view replacement_{};
  /// @brief Why; written last in the deprecation when not empty.
  std::string_view message_{};
  /// @brief The default, or empty.
  std::string_view default_text_{};
  /// @brief The environment variable, or empty.
  std::string_view environment_{};
};

/// @brief Write a deprecation as `(deprecated[; use <replacement>][; <message>])`.
/// @param sink The destination.
/// @param replacement What to use instead, or empty.
/// @param message Why, or empty.
constexpr auto write_deprecation(text_sink& sink, std::string_view replacement, std::string_view message) -> void {
  sink.write("(deprecated");
  if (!replacement.empty()) {
    sink.write("; use ");
    sink.write(replacement);
  }
  if (!message.empty()) {
    sink.write("; ");
    sink.write(message);
  }
  sink.write(')');
}

/// @brief Walk from a command up to the root, collecting indices.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command.
/// @param path Destination for the root-first index path.
/// @return The number of indices written.
///
/// Bounded by the tree's own node capacity, so no allocation and no unbounded
/// recursion: a malformed parent chain cannot spin here.
template <capacities Caps>
constexpr auto collect_path(command_tree<Caps> const& tree, std::size_t command, std::array<std::size_t, Caps.max_nodes_>& path)
    -> std::size_t {
  std::size_t depth = 0;
  for (std::size_t node = command; node != npos && depth < Caps.max_nodes_; node = tree.nodes_.at(node).parent_) {
    path.at(depth++) = node;
  }
  // Collected leaf-first; reverse in place so callers read it root-first.
  for (std::size_t index = 0; index * 2 + 1 < depth; ++index) {
    auto const mirror  = depth - 1 - index;
    auto const carried = path.at(index);
    path.at(index)     = path.at(mirror);
    path.at(mirror)    = carried;
  }
  return depth;
}

/// @brief The name of the positional a missing-argument failure concerns.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree the parse ran against.
/// @param error The failure being described.
/// @return The positional's name, or an empty view when it cannot be resolved.
template <capacities Caps>
constexpr auto missing_positional_name(command_tree<Caps> const& tree, parse_error const& error) -> std::string_view {
  if (error.command_index_ >= tree.count_ || error.positional_index_ == npos) {
    return {};
  }
  auto const& node = tree.nodes_.at(error.command_index_);
  if (error.positional_index_ >= node.positional_count_) {
    return {};
  }
  return node.positionals_.at(error.positional_index_).name_.view();
}

/// @brief The canonical long name of the option a failure concerns.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree the parse ran against.
/// @param error The failure being described.
/// @return The option's long name, or an empty view when it cannot be resolved.
template <capacities Caps>
constexpr auto failing_option_name(command_tree<Caps> const& tree, parse_error const& error) -> std::string_view {
  if (error.command_index_ >= tree.count_ || error.option_index_ == npos) {
    return {};
  }
  auto const& node = tree.nodes_.at(error.command_index_);
  if (error.option_index_ >= node.option_count_) {
    return {};
  }
  return node.options_.at(error.option_index_).long_name_.view();
}

/// @brief The constraint group a failure concerns.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree the parse ran against.
/// @param error The failure being described.
/// @return A pointer to the group, or null when it cannot be resolved.
template <capacities Caps>
constexpr auto failing_constraint(command_tree<Caps> const& tree, parse_error const& error) -> constraint_node<Caps> const* {
  if (error.command_index_ >= tree.count_ || error.constraint_index_ == npos) {
    return nullptr;
  }
  auto const& node = tree.nodes_.at(error.command_index_);
  if (error.constraint_index_ >= node.constraint_count_) {
    return nullptr;
  }
  return &node.constraints_.at(error.constraint_index_);
}

/// @brief The text of the candidate an unknown-choice failure suggests.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree the parse ran against.
/// @param error The failure being described.
/// @return The candidate's text, or an empty view when there is no suggestion.
///
/// The error carries the candidate's index and not its text, so it stays a small
/// value; the text is read here from the option or positional it names.
template <capacities Caps>
constexpr auto suggested_candidate(command_tree<Caps> const& tree, parse_error const& error) -> std::string_view {
  if (error.suggestion_index_ == npos || error.command_index_ >= tree.count_) {
    return {};
  }
  auto const& node = tree.nodes_.at(error.command_index_);
  if (error.option_index_ != npos) {
    if (error.option_index_ >= node.option_count_) {
      return {};
    }
    auto const& candidates = node.options_.at(error.option_index_).completion_.candidates_;
    return error.suggestion_index_ < candidates.size() ? candidates[error.suggestion_index_].view() : std::string_view{};
  }
  if (error.positional_index_ == npos || error.positional_index_ >= node.positional_count_) {
    return {};
  }
  auto const& candidates = node.positionals_.at(error.positional_index_).completion_.candidates_;
  return error.suggestion_index_ < candidates.size() ? candidates[error.suggestion_index_].view() : std::string_view{};
}

} // namespace detail

/// @brief Render the usage line for one command.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command to describe.
/// @param sink The destination.
/// @return What was written, what was required, and whether it truncated.
///
/// The command is named by its full path from the root (`tool copy`, not
/// `copy`), because a usage line is something a reader retypes.
export template <capacities Caps>
constexpr auto render_usage(command_tree<Caps> const& tree, std::size_t command, text_sink& sink) -> render_result {
  if (command >= tree.count_) {
    return sink.result();
  }
  auto const& node = tree.nodes_.at(command);

  sink.write("Usage: ");

  std::array<std::size_t, Caps.max_nodes_> path{};
  auto const                               depth = detail::collect_path(tree, command, path);
  for (std::size_t index = 0; index < depth; ++index) {
    if (index > 0) {
      sink.write(' ');
    }
    sink.write(tree.nodes_.at(path.at(index)).name_.view());
  }

  // Options inherited from an ancestor are accepted here too, so they count: a
  // subcommand that declares none of its own still takes the root's.
  auto shown_options = std::size_t{0};
  for (auto owner = command; owner != npos; owner = tree.nodes_.at(owner).parent_) {
    auto const& declaring = tree.nodes_.at(owner);
    for (std::size_t index = 0; index < declaring.option_count_; ++index) {
      if (detail::shown(declaring.options_.at(index).visibility_)) {
        ++shown_options;
      }
    }
  }
  if (shown_options > 0) {
    sink.write(" [OPTIONS]");
  }

  for (std::size_t index = 0; index < node.positional_count_; ++index) {
    auto const& positional = node.positionals_.at(index);
    // Required positionals are angle-bracketed, optional ones square-bracketed
    // — the convention every command-line reader already knows.
    sink.write(positional.required_ ? " <" : " [");
    sink.write(positional.name_.view());
    if (positional.maximum_count_ > 1) {
      sink.write("...");
    }
    sink.write(positional.required_ ? '>' : ']');
  }

  // A command with children accepts one, and the reader needs to know that
  // even though the children are listed further down. Hidden children do not
  // count: help names none of them, so a usage line that promised a command
  // would promise one the page cannot show.
  if (detail::has_shown_child(tree, command)) {
    sink.write(" <command>");
  }

  return sink.result();
}

/// @brief Render complete help text for one command.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree.
/// @param command Pre-order index of the command to describe.
/// @param sink The destination.
/// @param options How to draw the page; plain by default. With
///        `render_options{.color_ = true}` section headers are bold and command and
///        option names cyan, and the usage line stays plain (SPEC-RENDER-10).
/// @return What was written, what was required, and whether it truncated.
///
/// Sections are emitted only when they have content, so a bare command does
/// not render a page of empty headings. Options inherited from ancestors get
/// their own section rather than being merged into the local list: the parser
/// genuinely accepts them here, so omitting them would be a lie, but listing
/// them as though they were declared on this command would be a different one.
export template <capacities Caps>
constexpr auto render_help(command_tree<Caps> const& tree, std::size_t command, text_sink& sink, render_options options = {})
    -> render_result {
  if (command >= tree.count_) {
    return sink.result();
  }
  auto const& node  = tree.nodes_.at(command);
  auto const  color = options.color_;

  if (!node.summary_.empty()) {
    sink.write(node.summary_.view());
    sink.write("\n\n");
  }

  render_usage(tree, command, sink);
  sink.write('\n');

  if (!node.description_.empty()) {
    sink.write('\n');
    sink.write(node.description_.view());
    sink.write('\n');
  }

  // One column width for every label in this render, so the sections align
  // with each other rather than each aligning only internally.
  std::size_t width = 0;
  auto const  widen = [&width](std::size_t candidate) {
    if (candidate > width) {
      width = candidate;
    }
  };
  for (std::size_t index = 0; index < node.option_count_; ++index) {
    if (detail::shown(node.options_.at(index).visibility_)) {
      widen(detail::option_label_width(node.options_.at(index)));
    }
  }
  for (std::size_t ancestor = node.parent_; ancestor != npos; ancestor = tree.nodes_.at(ancestor).parent_) {
    auto const& parent = tree.nodes_.at(ancestor);
    for (std::size_t index = 0; index < parent.option_count_; ++index) {
      if (detail::shown(parent.options_.at(index).visibility_)) {
        widen(detail::option_label_width(parent.options_.at(index)));
      }
    }
  }
  for (std::size_t index = 0; index < node.positional_count_; ++index) {
    widen(node.positionals_.at(index).name_.size());
  }
  for (std::size_t index = 0; index < tree.count_; ++index) {
    if (tree.nodes_.at(index).parent_ == command && detail::shown(tree.nodes_.at(index).visibility_)) {
      widen(detail::command_label_width(tree.nodes_.at(index)));
    }
  }

  // Padding is emitted only when something follows it. A description-less entry
  // ends at its label instead of trailing spaces to a column nobody can see —
  // which matters more than it sounds: a derived tree has no descriptions at
  // all, so every line of its help would otherwise carry invisible trailing
  // whitespace.
  // `required` is annotated rather than encoded in the label because an option's
  // label already carries its spelling and value placeholder; a reader looking
  // for what they must supply reads the annotation column, the same one
  // `(deprecated)` uses. Positionals need no equivalent — usage already
  // distinguishes them with `<>` versus `[]`.
  auto const write_padded = [&sink, width](std::size_t used, detail::annotations const& note) {
    if (note.description_.empty() && !note.deprecated_ && !note.required_ && note.default_text_.empty() &&
        note.environment_.empty()) {
      return;
    }
    // Always at least two spaces, so an over-wide label pushes its description
    // right rather than colliding with it.
    sink.fill(' ', used < width ? width - used + 2 : 2);
    sink.write(note.description_);
    auto       written  = !note.description_.empty();
    auto const separate = [&sink, &written] {
      if (written) {
        sink.write(' ');
      }
      written = true;
    };
    // Requiredness before lifecycle: whether a reader must supply the option is
    // the fact that changes what they type.
    if (note.required_) {
      separate();
      sink.write("(required)");
    }
    if (note.deprecated_) {
      separate();
      detail::write_deprecation(sink, note.replacement_, note.message_);
    }
    // The default after them: it is what the argument holds when the reader says
    // nothing, so it closes the line the way a value closes a sentence. Where
    // else a value can come from, the environment, follows it.
    if (!note.default_text_.empty()) {
      separate();
      sink.write("(default: ");
      sink.write(note.default_text_);
      sink.write(')');
    }
    if (!note.environment_.empty()) {
      separate();
      sink.write("(env: ");
      sink.write(note.environment_);
      sink.write(')');
    }
  };

  // The annotations of an option, as every section that lists one writes them.
  auto const option_note = [](auto const& option) {
    return detail::annotations{.description_  = option.description_.view(),
                               .required_     = option.required_,
                               .deprecated_   = option.visibility_ == visibility::deprecated,
                               .replacement_  = option.deprecation_.replacement_.view(),
                               .message_      = option.deprecation_.message_.view(),
                               .default_text_ = option.default_value_.view(),
                               .environment_  = option.environment_.view()};
  };

  if (node.positional_count_ > 0) {
    sink.write('\n');
    detail::write_header(sink, color, "Arguments:");
    sink.write('\n');
    for (std::size_t index = 0; index < node.positional_count_; ++index) {
      auto const& positional = node.positionals_.at(index);
      sink.write("  ");
      sink.write(positional.name_.view());
      write_padded(positional.name_.size(), detail::annotations{.description_  = positional.description_.view(),
                                                                .default_text_ = positional.default_value_.view()});
      sink.write('\n');
    }
  }

  if (std::ranges::any_of(std::views::iota(std::size_t{0}, node.option_count_),
                          [&node](std::size_t index) { return detail::shown(node.options_.at(index).visibility_); })) {
    sink.write('\n');
    detail::write_header(sink, color, "Options:");
    sink.write('\n');
    for (std::size_t index = 0; index < node.option_count_; ++index) {
      auto const& option = node.options_.at(index);
      if (!detail::shown(option.visibility_)) {
        continue;
      }
      sink.write("  ");
      detail::write_option_label(option, sink, color);
      write_padded(detail::option_label_width(option), option_note(option));
      sink.write('\n');
    }
  }

  // Ancestors are walked leaf-first here; the nearest enclosing command's
  // options are the ones a reader is most likely to be looking for.
  auto wrote_global_heading = false;
  for (std::size_t ancestor = node.parent_; ancestor != npos; ancestor = tree.nodes_.at(ancestor).parent_) {
    auto const& parent = tree.nodes_.at(ancestor);
    for (std::size_t index = 0; index < parent.option_count_; ++index) {
      auto const& option = parent.options_.at(index);
      if (!detail::shown(option.visibility_)) {
        continue;
      }
      if (!wrote_global_heading) {
        sink.write('\n');
        detail::write_header(sink, color, "Global options:");
        sink.write('\n');
        wrote_global_heading = true;
      }
      sink.write("  ");
      detail::write_option_label(option, sink, color);
      write_padded(detail::option_label_width(option), option_note(option));
      sink.write('\n');
    }
  }

  // Declared constraints are enforced by the library but invisible in the
  // declaration a reader sees, so help is the only place they can surface.
  if (node.constraint_count_ > 0) {
    sink.write('\n');
    detail::write_header(sink, color, "Constraints:");
    sink.write('\n');
    for (std::size_t index = 0; index < node.constraint_count_; ++index) {
      auto const& group = node.constraints_.at(index);
      sink.write("  ");
      if (!group.name_.empty()) {
        sink.write(group.name_.view());
        sink.write(": ");
      }
      sink.write(detail::constraint_phrase(group.kind_));
      for (std::size_t member = 0; member < group.members_.size(); ++member) {
        sink.write(member == 0 ? " " : ", ");
        sink.write(group.members_.items_.at(member).view());
      }
      sink.write('\n');
    }
  }

  auto wrote_commands_heading = false;
  for (std::size_t index = 0; index < tree.count_; ++index) {
    auto const& child = tree.nodes_.at(index);
    if (child.parent_ != command || !detail::shown(child.visibility_)) {
      continue;
    }
    if (!wrote_commands_heading) {
      sink.write('\n');
      detail::write_header(sink, color, "Commands:");
      sink.write('\n');
      wrote_commands_heading = true;
    }
    sink.write("  ");
    detail::write_command_label(child, sink, color);
    write_padded(detail::command_label_width(child),
                 detail::annotations{.description_ = child.summary_.view(),
                                     .deprecated_  = child.visibility_ == visibility::deprecated,
                                     .replacement_ = child.deprecation_.replacement_.view(),
                                     .message_     = child.deprecation_.message_.view()});
    sink.write('\n');
  }

  return sink.result();
}

/// @brief The one-line explanation of a parse-failure category.
/// @param category The failure category.
/// @return A lowercase phrase, with no trailing punctuation and no context.
///
/// Exported on its own because a caller may want the phrase without etcli's
/// surrounding layout — and because keeping it total over the enumeration
/// means a new category is a compile error here rather than a silently empty
/// diagnostic.
export constexpr auto parse_error_text(parse_error_category category) -> std::string_view {
  switch (category) {
  case parse_error_category::none:
    return {};
  case parse_error_category::unknown_command:
    return "unrecognized command";
  case parse_error_category::unknown_long_option:
    return "unrecognized option";
  case parse_error_category::unknown_short_option:
    return "unrecognized short option";
  case parse_error_category::missing_option_value:
    return "option requires a value";
  case parse_error_category::unexpected_option_value:
    return "option takes no value";
  case parse_error_category::unknown_choice:
    return "unrecognized choice value";
  case parse_error_category::rejected_value:
    return "invalid value";
  case parse_error_category::missing_required_positional:
    return "missing required argument";
  case parse_error_category::too_many_positionals:
    return "unexpected extra argument";
  case parse_error_category::capacity_exceeded:
    return "too many occurrences";
  case parse_error_category::missing_required_option:
    return "missing required option";
  case parse_error_category::constraint_violated:
    return "constraint not satisfied";
  }
  return {};
}

/// @brief Render a parse failure as a diagnostic line.
/// @tparam Caps Capacity profile of the declaration.
/// @param tree The declaration tree the parse ran against.
/// @param error The failure to describe.
/// @param sink The destination: a `text_sink`, or any `character_sink`.
/// @return What was written, what was required, and whether it truncated.
///
/// Renders nothing at all for `parse_error_category::none`, so a caller can
/// call this unconditionally after a parse and print only what comes back.
///
/// The line names the offending token when there is one, and the missing
/// declaration when there is not — a missing required positional has no token
/// to quote, and quoting the empty string there would be worse than saying
/// which argument is absent.
export template <capacities Caps, character_sink Sink>
constexpr auto render_parse_error(command_tree<Caps> const& tree, parse_error const& error, Sink& sink) -> render_result {
  if (error.category_ == parse_error_category::none) {
    return sink.result();
  }

  sink.write("error: ");
  sink.write(parse_error_text(error.category_));

  if (error.category_ == parse_error_category::unknown_short_option && error.short_name_ != no_short_name) {
    sink.write(" '-");
    sink.write(error.short_name_);
    sink.write('\'');
  } else if (error.category_ == parse_error_category::missing_required_positional) {
    auto const name = detail::missing_positional_name(tree, error);
    if (!name.empty()) {
      sink.write(" <");
      sink.write(name);
      sink.write('>');
    }
  } else if (error.category_ == parse_error_category::missing_required_option) {
    auto const name = detail::failing_option_name(tree, error);
    if (!name.empty()) {
      sink.write(" '");
      sink.write(name);
      sink.write('\'');
    }
  } else if (error.category_ == parse_error_category::constraint_violated) {
    // The group is restated in full rather than named, because a group's name
    // is optional and a reader who has not read the help has no way to look one
    // up. Naming it too, when it has a name, keeps the diagnostic and the
    // Constraints section of help talking about the same thing.
    if (auto const* group = detail::failing_constraint(tree, error); group != nullptr) {
      sink.write(": ");
      if (!group->name_.empty()) {
        sink.write(group->name_.view());
        sink.write(": ");
      }
      sink.write(detail::constraint_phrase(group->kind_));
      for (std::size_t member = 0; member < group->members_.size(); ++member) {
        sink.write(member == 0 ? " " : ", ");
        sink.write(group->members_[member].view());
      }
    }
  } else if (error.environment_ && error.category_ == parse_error_category::unexpected_option_value) {
    // A value from the environment is quoted whole, as the option it would have
    // been typed to: `'--color=yes'`, however long the value is.
    sink.write(" '");
    sink.write(detail::failing_option_name(tree, error));
    sink.write('=');
    sink.write(error.token_);
    sink.write('\'');
  } else if (!error.token_.empty() || error.category_ == parse_error_category::rejected_value) {
    // A rejected value is quoted even when it is empty (`--port=`): the line
    // says which value, and nothing else in it does.
    sink.write(" '");
    sink.write(error.token_);
    sink.write('\'');
  }

  // A rejected value ends with the validator's own words, as it returned them.
  if (error.category_ == parse_error_category::rejected_value && !error.message_.empty()) {
    sink.write(": ");
    sink.write(error.message_);
  }

  // The suggestion, when there is one: the declared candidate nearest an unknown
  // choice value, or the declared spelling nearest an unknown command or option.
  auto const suggestion =
      error.category_ == parse_error_category::unknown_choice ? detail::suggested_candidate(tree, error) : error.suggestion();
  if (!suggestion.empty()) {
    sink.write("; did you mean '");
    sink.write(suggestion);
    sink.write("'?");
  }

  return sink.result();
}

} // namespace etcli
