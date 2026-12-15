/// @file etcli-run-dispatch.cppm
/// @brief `etcli.run:dispatch` — parse, call the matched handler, write help or
/// the parse error; and the engine the runner shares.
///
/// `dispatch` and `run` do the same walk and differ in what they add, so there
/// is one engine, `detail::process`, and two callers. `dispatch` hands it one
/// writer, no colour and no warnings (SPEC-DISPATCH-1); `run` hands it stdout
/// and stderr, the colour decision and warnings on, and turns what it returns
/// into an exit code. Keeping one walk is what keeps the two from disagreeing
/// about when a handler is called.
///
/// Nothing here allocates. The help page is rendered into an array whose size is
/// the largest page of the tree, computed at compile time (SPEC-WRITE-2). A line
/// whose length depends on argv (a parse error quoting a token, a handler's
/// message) cannot be sized that way, so it goes through a small sink that
/// forwards each full chunk to the writer: the line is written whole, in as many
/// writes as it needs, and never truncated.

export module etcli.run:dispatch;

import etcli;
import :writer;
import :handlers;
import std;

namespace etcli {

/// @brief Which of the things `dispatch` does happened.
export enum class dispatch_outcome {
  help,          ///< A help outcome: the selected command's help was written.
  no_handler,    ///< A command with no handler matched: its help was written.
  handled,       ///< The command's handler was called, and succeeded or failed.
  parse_error,   ///< The parse failed: the error line was written.
  invalid_value, ///< A value did not convert: the error line was written.
};

/// @brief What `dispatch` did, with the failure it carries.
export struct dispatch_result {
  /// @brief Which of the cases happened.
  ///
  /// After a failed write (@ref write_failed) it names the step the walk had
  /// reached: `no_handler` also stands for a failed write while warning, before
  /// any handler was called.
  dispatch_outcome outcome_{dispatch_outcome::help};
  /// @brief The parse error, when @ref outcome_ is `parse_error`.
  parse_error error_{};
  /// @brief The handler's failure, when @ref outcome_ is `handled` and it failed.
  std::optional<handler_failure> failure_{};
  /// @brief The conversion failure, when @ref outcome_ is `invalid_value`.
  option_action_error action_error_{};
  /// @brief Whether a write, or a flush, reported failure (SPEC-RUN-11).
  bool write_failed_{false};

  /// @brief Whether a handler ran and returned a failure.
  /// @return True when @ref failure_ holds one.
  [[nodiscard]] constexpr auto handler_failed() const -> bool {
    return failure_.has_value();
  }

  /// @brief Whether a writer returned `false`.
  ///
  /// From the first failed write on, nothing more was written and no handler that
  /// had not run was called (SPEC-RUN-11).
  /// @return True when a write or a flush failed.
  [[nodiscard]] constexpr auto write_failed() const -> bool {
    return write_failed_;
  }
};

namespace detail {

/// @brief The largest help page of a tree, coloured, in bytes.
///
/// A coloured page is never shorter than the plain one, so this sizes both.
/// @tparam Tree The declaration tree.
template <auto Tree>
inline constexpr std::size_t help_capacity = [] {
  std::size_t largest = 0;
  for (std::size_t command = 0; command < Tree.size(); ++command) {
    text_sink  measure{std::span<char>{}};
    auto const needed = render_help(Tree, command, measure, render_options{.color_ = true}).required_;
    largest           = needed > largest ? needed : largest;
  }
  return largest;
}();

/// @brief A sink that forwards what it receives to a writer, a chunk at a time.
///
/// Satisfies `character_sink`, so `render_parse_error` can write through it. It
/// holds one small buffer and flushes it to the writer when it fills and when
/// `finish` is called, so a line of any length is written whole. It shares a
/// failure flag with the walk it belongs to: once a write has failed it forwards
/// nothing more (SPEC-RUN-11).
class line_sink {
public:
  /// @brief Forward to a writer.
  /// @param out The destination of every chunk.
  /// @param failed Set when a write fails; nothing is forwarded while it is set.
  constexpr line_sink(writer const& out, bool& failed) noexcept : _out{&out}, _failed{&failed} {
  }

  /// @brief Append text.
  /// @param text The characters to append.
  /// @return False once any write to the writer has failed.
  constexpr auto write(std::string_view text) -> bool {
    for (char const character : text) {
      write(character);
    }
    return !*_failed;
  }

  /// @brief Append one character.
  /// @param character The character to append.
  /// @return False once any write to the writer has failed.
  constexpr auto write(char character) -> bool {
    if (_used == _buffer.size()) {
      drain();
    }
    _buffer[_used++] = character;
    ++_required;
    return !*_failed;
  }

  /// @brief Forward what is buffered.
  constexpr auto finish() -> void {
    drain();
  }

  /// @brief What was forwarded.
  /// @return Every byte counted, and whether a write failed.
  [[nodiscard]] constexpr auto result() const -> render_result {
    return {.size_ = _required, .required_ = _required, .truncated_ = *_failed};
  }

private:
  constexpr auto drain() -> void {
    if (_used != 0 && !*_failed && !(*_out)(std::string_view{_buffer.data(), _used})) {
      *_failed = true;
    }
    _used = 0;
  }

  writer const*         _out;
  bool*                 _failed;
  std::array<char, 256> _buffer{};
  std::size_t           _used{};
  std::size_t           _required{};
};

static_assert(character_sink<line_sink>);

/// @brief Write one line: the parts, then a newline, as one forwarded line.
/// @tparam Parts `std::string_view`-convertible types.
/// @param out The destination.
/// @param failed Set when a write fails; nothing is written while it is set.
/// @param parts The pieces, in order.
template <typename... Parts>
constexpr auto write_line(writer const& out, bool& failed, Parts const&... parts) -> void {
  line_sink sink{out, failed};
  (sink.write(std::string_view{parts}), ...);
  sink.write('\n');
  sink.finish();
}

/// @brief Flush a writer unless a write has already failed; a failed flush is a failed write.
/// @param out The destination.
/// @param failed Set when the flush fails.
constexpr auto flush_unless_failed(writer const& out, bool& failed) -> void {
  if (!failed && !out.flush()) {
    failed = true;
  }
}

/// @brief Where a walk writes, and what it adds.
struct session {
  /// @brief Help goes here.
  writer const* out_;
  /// @brief Errors and warnings go here.
  writer const* err_;
  /// @brief Whether help is coloured.
  bool color_;
  /// @brief Whether the deprecated commands and options that were used are warned about.
  bool warn_;
  /// @brief Set by the first write or flush that fails; nothing is written after it.
  bool* failed_;
};

/// @brief Write a command's help in one write, and flush.
/// @tparam Tree The declaration tree.
/// @param io Where to write.
/// @param command The command whose help to write.
template <auto Tree>
constexpr auto write_help(session const& io, std::size_t command) -> void {
  std::array<char, help_capacity<Tree>> page{};
  text_sink                             sink{page};
  render_help(Tree, command, sink, render_options{.color_ = io.color_});
  if (!*io.failed_ && !(*io.out_)(sink.view())) {
    *io.failed_ = true;
  }
  flush_unless_failed(*io.out_, *io.failed_);
}

/// @brief Write the parse error line, whole, and flush.
/// @tparam Tree The declaration tree.
/// @param io Where to write.
/// @param error The parse error.
template <auto Tree>
constexpr auto write_parse_error(session const& io, parse_error const& error) -> void {
  line_sink sink{*io.err_, *io.failed_};
  render_parse_error(Tree, error, sink);
  sink.write('\n');
  sink.finish();
  flush_unless_failed(*io.err_, *io.failed_);
}

/// @brief Write the line for a value that did not convert, and flush.
///
/// Names the option, by its canonical long name, or the positional, and says what
/// went wrong; it does not quote the token, so the line is short whatever the
/// token's length (SPEC-RUN-12).
/// @tparam Tree The declaration tree.
/// @param io Where to write.
/// @param error The action failure.
template <auto Tree>
constexpr auto write_action_error(session const& io, option_action_error const& error) -> void {
  line_sink sink{*io.err_, *io.failed_};
  sink.write("error: ");
  switch (error.category_) {
  case option_action_error_category::conversion_failed:
    sink.write("invalid value for ");
    break;
  case option_action_error_category::capacity_exceeded:
    sink.write("too many values for ");
    break;
  case option_action_error_category::counter_overflow:
    sink.write("too many occurrences of ");
    break;
  }
  if (error.command_index_ < Tree.size()) {
    auto const& node = Tree.nodes_[error.command_index_];
    if (error.option_index_ < node.option_count_) {
      sink.write('\'');
      sink.write(node.options_[error.option_index_].long_name_.view());
      sink.write('\'');
    } else if (error.positional_index_ < node.positional_count_) {
      sink.write('\'');
      sink.write(node.positionals_[error.positional_index_].name_.view());
      sink.write('\'');
    }
  }
  sink.write('\n');
  sink.finish();
  flush_unless_failed(*io.err_, *io.failed_);
}

/// @brief Write one warning line: `warning: '<name>' is deprecated[; use <replacement>][; <message>]`.
/// @param io Where to write.
/// @param name The command's or option's canonical name.
/// @param replacement What to use instead, or empty.
/// @param message Why, or empty.
constexpr auto write_warning(session const& io, std::string_view name, std::string_view replacement, std::string_view message)
    -> void {
  line_sink sink{*io.err_, *io.failed_};
  sink.write("warning: '");
  sink.write(name);
  sink.write("' is deprecated");
  if (!replacement.empty()) {
    sink.write("; use ");
    sink.write(replacement);
  }
  if (!message.empty()) {
    sink.write("; ");
    sink.write(message);
  }
  sink.write('\n');
  sink.finish();
}

/// @brief Warn about the selected command if it is deprecated, then once for each
/// deprecated option the parse recorded.
///
/// The command's line comes first; no line is written for a deprecated ancestor.
/// Then the options, ancestors first and each command's own in declaration order,
/// one line per option however often it was used, naming the canonical long name
/// whatever spelling was typed. An option filled from the environment was
/// recorded like a typed one, so it warns the same (SPEC-RUN-8).
/// @tparam Tree The declaration tree.
/// @param io Where to write.
/// @param state The parse.
template <auto Tree>
constexpr auto write_deprecations(session const& io, default_state<Tree> const& state) -> void {
  auto warned = false;
  if (auto const& selected = Tree.nodes_[state.command_index()]; selected.visibility_ == visibility::deprecated) {
    write_warning(io, selected.name_.view(), selected.deprecation_.replacement_.view(), selected.deprecation_.message_.view());
    warned = true;
  }
  std::array<std::size_t, Tree.nodes_.size()> chain{};
  std::size_t                                 depth = 0;
  for (auto command = state.command_index(); command != npos && depth < chain.size(); command = Tree.nodes_[command].parent_) {
    chain[depth++] = command;
  }
  for (auto position = depth; position-- > 0;) {
    auto const  command = chain[position];
    auto const& node    = Tree.nodes_[command];
    for (std::size_t option = 0; option < node.option_count_; ++option) {
      auto const& declared = node.options_[option];
      if (declared.visibility_ == visibility::deprecated && state.option_present(command, option)) {
        write_warning(io, declared.long_name_.view(), declared.deprecation_.replacement_.view(),
                      declared.deprecation_.message_.view());
        warned = true;
      }
    }
  }
  if (warned) {
    flush_unless_failed(*io.err_, *io.failed_);
  }
}

/// @brief Call one entry's handler, when its command is the one that matched.
/// @tparam Tree The declaration tree.
/// @tparam Entry The entry type.
/// @param entry The entry.
/// @param state The parse.
/// @param io Where to write.
/// @param result Receives what happened.
/// @return True when the entry's command matched, so no other entry is tried.
template <auto Tree, typename Entry>
constexpr auto call_entry(Entry const& entry, default_state<Tree> const& state, session const& io, dispatch_result& result)
    -> bool {
  constexpr auto command = entry_command<Tree, Entry>;
  if (state.command_index() != command) {
    return false;
  }
  frame<Tree, command> built{};
  if (auto const filled = built.fill(state); !filled) {
    write_action_error<Tree>(io, filled.error());
    result = {.outcome_ = dispatch_outcome::invalid_value, .action_error_ = filled.error()};
    return true;
  }
  invocation<Tree, command> const call{state, built.results()};
  result.outcome_ = dispatch_outcome::handled;
  if (auto const outcome = std::invoke(entry.handler_, call); !outcome) {
    result.failure_ = outcome.error();
  }
  return true;
}

/// @brief The walk both `dispatch` and `run` do.
/// @tparam Tree The declaration tree.
/// @tparam Entries The handler table's entries.
/// @param table The handlers.
/// @param arguments The tokens, program name excluded.
/// @param io Where to write, and what to add.
/// @return What happened.
template <auto Tree, typename... Entries>
constexpr auto process(handler_table<Tree, Entries...> const& table, borrowed_arguments const& arguments, session const& io)
    -> dispatch_result {
  auto const state = parse<Tree>(arguments);
  if (state.help_requested()) {
    write_help<Tree>(io, state.command_index());
    return {.outcome_ = dispatch_outcome::help, .write_failed_ = *io.failed_};
  }
  if (state.failed()) {
    write_parse_error<Tree>(io, state.error());
    return {.outcome_ = dispatch_outcome::parse_error, .error_ = state.error(), .write_failed_ = *io.failed_};
  }
  if (io.warn_) {
    write_deprecations<Tree>(io, state);
    if (*io.failed_) {
      // No handler is called after a failed write (SPEC-RUN-11).
      return {.outcome_ = dispatch_outcome::no_handler, .write_failed_ = true};
    }
  }
  dispatch_result result{.outcome_ = dispatch_outcome::no_handler};
  auto const      called =
      std::apply([&](auto const&... entry) { return (call_entry<Tree>(entry, state, io, result) || ...); }, table.entries());
  if (!called) {
    write_help<Tree>(io, state.command_index());
  }
  result.write_failed_ = *io.failed_;
  return result;
}

} // namespace detail

/// @brief Parse, call the matched command's handler, and write help or the parse error.
///
/// On a help outcome it writes the plain help of the selected command; on a match
/// with a handler it calls it; on a match without one it writes that command's
/// help; on a parse error it writes the `render_parse_error` line and a newline.
/// A value that does not convert is reported the same way, as a line naming the
/// option or positional, and the handler is not called (`invalid_value`). It
/// never colours, never warns, never reads the environment and never chooses an
/// exit code (SPEC-DISPATCH-1): the returned `dispatch_result` says what happened
/// and carries the failure, and the program decides what to do with it. A program
/// that wants the environment fallback calls `with_environment` first. Help and
/// error lines are written with the writer's flush after them; the handler's own
/// output is its business. When a write or a flush fails, nothing more is written,
/// no handler that had not run is called, and the result's `write_failed()` is
/// true.
///
/// @tparam Caps The tree's capacity profile.
/// @tparam Tree The declaration tree the handler table was declared for.
/// @tparam Entries The table's entry types.
/// @param tree The tree, the same value as `Tree`; the table's `Tree` is what is
///        used, and a different value of the same type is the caller's mistake.
/// @param handlers The handler table, from `etcli::handlers<tree>(...)`.
/// @param arguments The tokens to parse, program name excluded.
/// @param out Where help and the error line go.
/// @return What happened.
export template <capacities Caps, auto Tree, typename... Entries>
[[nodiscard]] constexpr auto dispatch(command_tree<Caps> const& tree, handler_table<Tree, Entries...> const& handlers,
                                      borrowed_arguments const& arguments, writer const& out) -> dispatch_result {
  static_assert(std::same_as<command_tree<Caps>, std::remove_cvref_t<decltype(Tree)>>,
                "etcli dispatch: the tree and the handler table were declared with different capacity profiles");
  static_cast<void>(tree);
  bool failed = false;
  return detail::process(handlers, arguments,
                         detail::session{.out_ = &out, .err_ = &out, .color_ = false, .warn_ = false, .failed_ = &failed});
}

} // namespace etcli
