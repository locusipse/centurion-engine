/// @file etcli-run-handlers.cppm
/// @brief `etcli.run:handlers` — the handler table and the typed invocation a
/// handler receives.
///
/// A handler is attached to a command by path, in a table beside the tree
/// and not inside it. The tree stays a constant value that the
/// parser, the renderer and a foreign renderer all read; a function pointer in a
/// node would have to be type-erased to fit one declaration type, and cast back
/// by the handler, and a cast to the wrong command reads the wrong type without
/// a diagnostic. Here the handler's parameter *is* the command's invocation, so
/// the compiler checks what etcli-zig can only document, and the table is
/// checked against the tree when it is declared: a path that names no command,
/// a path named twice, and a handler that does not fit are compile errors, each
/// with a fixture in `tests/compile_fail/`.

export module etcli.run:handlers;

import etcli;
import :writer;
import std;

namespace etcli {

/// @brief Why a handler failed: a name, and optionally a message.
///
/// The runner writes `error: <name>` or `error: <name>: <message>`. Both views must outlive the run: a string literal does, and a
/// view into a handler's local storage does not.
export struct handler_failure {
  /// @brief A short, stable name for the failure, such as `no_such_file`.
  std::string_view name_{};
  /// @brief Detail for a reader, or nothing.
  std::optional<std::string_view> message_{};

  /// @brief Compare two failures by their name and message.
  /// @return True when both are equal.
  [[nodiscard]] constexpr auto operator==(handler_failure const&) const -> bool = default;
};

/// @brief What a handler returns: success, or a failure for the runner to report.
export using handler_result = std::expected<void, handler_failure>;

/// @brief The hook a program gives the runner to report a failure itself.
///
/// Called with the failure and the stderr writer. It returns the exit code to
/// use, or `std::nullopt` for the configured `handler_error_` code.
export using failure_hook = callable_ref<std::optional<int>(handler_failure const&, writer const&)>;

namespace detail {

/// @brief A string literal as a template argument: the path of an `on` entry.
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

/// @brief The parse state a default `parse<Tree>` returns.
/// @tparam Tree The declaration tree.
template <auto const& Tree>
using default_state = decltype(parse<Tree>(std::declval<borrowed_arguments const&>()));

/// @brief The command a path names, or `npos`.
/// @tparam Tree The declaration tree.
/// @param path The canonical command path without the root, words separated by
///        one space; empty for the root.
/// @return The command's pre-order index.
template <auto const& Tree>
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

/// @brief How many commands lie on the path from the root to a command.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's index.
template <auto const& Tree, std::size_t Command>
consteval auto chain_length() -> std::size_t {
  std::size_t length = 0;
  for (auto current = Command; current != npos; current = Tree.nodes_[current].parent_) {
    ++length;
  }
  return length;
}

/// @brief The commands from the root to a command, root first.
/// @tparam Tree The declaration tree.
/// @tparam Command The command's index.
template <auto const& Tree, std::size_t Command>
inline constexpr auto chain_of = [] {
  std::array<std::size_t, chain_length<Tree, Command>()> chain{};
  auto                                                   slot = chain.size();
  for (auto current = Command; current != npos; current = Tree.nodes_[current].parent_) {
    chain[--slot] = current;
  }
  return chain;
}();

/// @brief The position of a command on another command's chain, or `npos`.
/// @tparam Tree The declaration tree.
/// @tparam Command The command whose chain is searched.
/// @tparam Member The command looked for.
template <auto const& Tree, std::size_t Command, std::size_t Member>
consteval auto chain_position() -> std::size_t {
  for (std::size_t index = 0; index < chain_of<Tree, Command>.size(); ++index) {
    if (chain_of<Tree, Command>[index] == Member) {
      return index;
    }
  }
  return npos;
}

/// @brief The result tuple and the storage tuple of one chain.
/// @tparam Tree The declaration tree.
/// @tparam Command The command whose chain is described.
/// @tparam Positions The positions on the chain.
template <auto const& Tree, std::size_t Command, std::size_t... Positions>
consteval auto chain_types(std::index_sequence<Positions...>)
    -> std::pair<std::tuple<command_result<Tree, chain_of<Tree, Command>[Positions]>...>,
                 std::tuple<result_storage<Tree, chain_of<Tree, Command>[Positions]>...>>;

/// @brief The results of a command and of every ancestor, root first.
/// @tparam Tree The declaration tree.
/// @tparam Command The command.
template <auto const& Tree, std::size_t Command>
using chain_results =
    typename decltype(chain_types<Tree, Command>(std::make_index_sequence<chain_length<Tree, Command>()>{}))::first_type;

/// @brief The storage behind the repeated fields of those results.
/// @tparam Tree The declaration tree.
/// @tparam Command The command.
template <auto const& Tree, std::size_t Command>
using chain_storage =
    typename decltype(chain_types<Tree, Command>(std::make_index_sequence<chain_length<Tree, Command>()>{}))::second_type;

} // namespace detail

/// @brief What a handler is called with: one command's typed results and the parse.
///
/// `result()` is the command's own `command_result`;
/// `result<Ancestor>()` is an ancestor's, which holds the options the command
/// inherits from it; `state()` is the parse. Text fields and the spans of
/// repeated fields point into the runner's storage and into the arguments, and
/// are valid only during the call.
///
/// @tparam Tree The declaration tree.
/// @tparam Command The pre-order index of the command the handler serves.
export template <auto const& Tree, std::size_t Command>
class invocation {
public:
  /// @brief The parse state type of `Tree`.
  using state_type = detail::default_state<Tree>;

  /// @brief Refer to a parse and the results built from it. Made by the runner.
  /// @param state The parse.
  /// @param results The results of the command and its ancestors.
  constexpr invocation(state_type const& state, detail::chain_results<Tree, Command> const& results) noexcept
      : _state{&state}, _results{&results} {
  }

  /// @brief The command's own result.
  /// @return Its local options, then its local positionals.
  [[nodiscard]] constexpr auto result() const -> command_result<Tree, Command> const& {
    return std::get<detail::chain_length<Tree, Command>() - 1>(*_results);
  }

  /// @brief An ancestor's result: the options the command inherits from it.
  /// @tparam Ancestor The ancestor's pre-order index; the root is 0.
  /// @return The ancestor's `command_result`, whose positionals are absent.
  template <std::size_t Ancestor>
  [[nodiscard]] constexpr auto result() const -> command_result<Tree, Ancestor> const& {
    constexpr auto position = detail::chain_position<Tree, Command, Ancestor>();
    static_assert(position != npos, "etcli invocation: the command is not on the path of this invocation");
    return std::get<position>(*_results);
  }

  /// @brief The parse the invocation came from.
  /// @return The state, for anything the typed results do not carry.
  [[nodiscard]] constexpr auto state() const -> state_type const& {
    return *_state;
  }

private:
  state_type const*                           _state;
  detail::chain_results<Tree, Command> const* _results;
};

namespace detail {

/// @brief Storage and results for one invocation, built in place.
///
/// The spans in the results point into the object's own storage, so it is never
/// copied or moved.
/// @tparam Tree The declaration tree.
/// @tparam Command The command being invoked.
template <auto const& Tree, std::size_t Command>
class frame {
public:
  /// @brief An empty frame.
  constexpr frame() = default;
  /// @brief A frame is not copied: its results point into it.
  frame(frame const&) = delete;
  /// @brief A frame is not assigned: its results point into it.
  auto operator=(frame const&) -> frame& = delete;

  /// @brief Build the results of the command and each ancestor, root first.
  /// @param state A parse that neither failed nor ended in help.
  /// @return The first action failure, or success.
  [[nodiscard]] constexpr auto fill(default_state<Tree> const& state) -> std::expected<void, option_action_error> {
    return [&]<std::size_t... Positions>(std::index_sequence<Positions...>) {
      std::expected<void, option_action_error> status{};
      (void)((status = fill_one<Positions>(state), status.has_value()) && ...);
      return status;
    }(std::make_index_sequence<chain_length<Tree, Command>()>{});
  }

  /// @brief The results built by `fill`.
  /// @return The tuple of results, root first.
  [[nodiscard]] constexpr auto results() const -> chain_results<Tree, Command> const& {
    return _results;
  }

private:
  template <std::size_t Position>
  constexpr auto fill_one(default_state<Tree> const& state) -> std::expected<void, option_action_error> {
    auto built = result_from<Tree, chain_of<Tree, Command>[Position]>(state, std::get<Position>(_storage));
    if (!built) {
      return std::unexpected(built.error());
    }
    std::get<Position>(_results) = *built;
    return {};
  }

  chain_storage<Tree, Command> _storage{};
  chain_results<Tree, Command> _results{};
};

} // namespace detail

/// @brief One entry of a handler table: a command's path and its handler.
/// @tparam Path The command's canonical path without the root; empty for the root.
/// @tparam Handler The handler's type.
export template <detail::path_literal Path, typename Handler>
struct handler_entry {
  /// @brief The handler.
  Handler handler_;

  /// @brief The path the entry names.
  /// @return The path text.
  [[nodiscard]] static constexpr auto path() -> std::string_view {
    return Path.view();
  }
};

/// @brief Name a command by its path and give it a handler.
///
/// `on<"copy">(copy)` serves `tool copy`, `on<"remote add">(add)` serves
/// `tool remote add`, and `on<"">(root)` serves the root. A path is the
/// canonical names, never an alias.
///
/// @tparam Path The command's path.
/// @tparam Handler The handler's type, deduced.
/// @param handler A callable taking `invocation<Tree, Command> const&` and
///        returning `handler_result`. It is copied into the table.
/// @return The entry, for `handlers`.
export template <detail::path_literal Path, typename Handler>
[[nodiscard]] constexpr auto on(Handler handler) -> handler_entry<Path, std::decay_t<Handler>> {
  return {std::move(handler)};
}

namespace detail {

/// @brief The command an entry's path names, or `npos`.
/// @tparam Tree The declaration tree.
/// @tparam Entry A `handler_entry`.
template <auto const& Tree, typename Entry>
inline constexpr std::size_t entry_command = command_for_path<Tree>(Entry::path());

/// @brief Whether an entry's handler fits its command.
/// @tparam Tree The declaration tree.
/// @tparam Entry A `handler_entry`.
template <auto const& Tree, typename Entry>
consteval auto entry_fits() -> bool {
  constexpr auto command = entry_command<Tree, Entry>;
  if constexpr (command == npos) {
    return false;
  } else {
    using handler_type = std::remove_cvref_t<decltype(std::declval<Entry const&>().handler_)>;
    using call_type    = invocation<Tree, command> const&;
    if constexpr (std::is_invocable_v<handler_type const&, call_type>) {
      return std::same_as<std::invoke_result_t<handler_type const&, call_type>, handler_result>;
    } else {
      return false;
    }
  }
}

/// @brief Whether no two entries name the same command.
/// @tparam Tree The declaration tree.
/// @tparam Entries The entries.
template <auto const& Tree, typename... Entries>
consteval auto distinct_commands() -> bool {
  constexpr std::array<std::size_t, sizeof...(Entries)> commands{entry_command<Tree, Entries>...};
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

/// @brief The handlers of a program, checked against its tree.
///
/// Every path must name a command of the tree, no path may appear twice, and
/// every handler must be callable, as a const object, with its command's
/// `invocation` and return `handler_result`. A command without
/// an entry has no handler. Built by `handlers`.
///
/// @tparam Tree The declaration tree.
/// @tparam Entries The `handler_entry` types.
export template <auto const& Tree, typename... Entries>
class handler_table {
  static_assert(((detail::entry_command<Tree, Entries> != npos) && ...), "etcli handlers: the path names no command of the tree");
  static_assert(detail::distinct_commands<Tree, Entries...>(), "etcli handlers: a command is named by two entries");
  static_assert((detail::entry_fits<Tree, Entries>() && ...),
                "etcli handlers: a handler does not fit its command: it must take its invocation and return handler_result");

public:
  /// @brief Hold the entries.
  /// @param entries The entries, from `on`.
  constexpr explicit handler_table(Entries... entries) : _entries{std::move(entries)...} {
  }

  /// @brief The entries, in declaration order.
  /// @return The tuple of entries.
  [[nodiscard]] constexpr auto entries() const -> std::tuple<Entries...> const& {
    return _entries;
  }

private:
  std::tuple<Entries...> _entries;
};

/// @brief Declare the handlers of a program beside its tree.
///
/// `etcli::handlers<tree>(etcli::on<"copy">(copy), etcli::on<"remote add">(add))`.
///
/// @tparam Tree The declaration tree the entries are checked against.
/// @tparam Entries The entry types, deduced.
/// @param entries The entries, from `on`.
/// @return The checked table, for `dispatch` and `run`.
export template <auto const& Tree, typename... Entries>
[[nodiscard]] constexpr auto handlers(Entries... entries) -> handler_table<Tree, Entries...> {
  return handler_table<Tree, Entries...>{std::move(entries)...};
}

} // namespace etcli
