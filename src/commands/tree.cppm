/// @file
/// @brief What a command family declares and binds with: the tree's capacity profile, the global options, and the
/// handler shims that read an invocation's typed values.
///
/// A family is a compile-time subtree built with `declare`, and a function that returns its handler entries bound to a
/// `session`. A consumer composes subtrees under its own root with `declare::subcommands`, gives the root the global
/// options (`global_options`), and builds one handler table from the entries (`handlers_of`). Handlers are generic
/// over the consumer's tree: a handler reads an option by its name in that tree (`field<"--input">(call)`), so the
/// consumer's tree and the family agree through names and kinds, which the compiler checks when the table is built.
export module centurion.engine.commands.tree;

export import centurion.engine.commands.context;

import std;
import etcli;
import etcli.run;

namespace centurion::engine::commands {

/// The default capacity profile, which `centurion-workflow` uses. The root and the engine's families fill 33 of its 40
/// nodes. A tree is a template argument and its size is part of every handler's type, so the default is as small as the
/// families allow. A consumer whose tree is larger (more commands of its own, longer help text) declares a profile of its
/// own and passes it to the families, `global_options` and `declare_for`: they are generic over it. `max_name_` bounds
/// names and values (the longest here is the environment variable `CENTURION_WORKFLOW_DATABASE`, 27 characters) and
/// `max_text_` bounds help text only.
export inline constexpr etcli::capacities tree_capacities{.max_name_          = 32,
                                                          .max_text_          = 80,
                                                          .max_aliases_       = 1,
                                                          .max_candidates_    = 4,
                                                          .max_options_       = 8,
                                                          .max_positionals_   = 3,
                                                          .max_group_members_ = 2,
                                                          .max_constraints_   = 1,
                                                          .max_children_      = 16,
                                                          .max_nodes_         = 40};

/// The declaration helpers of a capacity profile: `declare_for<Caps>::cmd`, `::opt`, `::pos`, `::options`,
/// `::subcommands` and the rest of etcli's authoring verbs, each with `Caps` applied.
/// @tparam Caps The profile.
export template <etcli::capacities Caps> using declare_for = etcli::declaration_profile<Caps>;

/// The declaration helpers of the default profile (`declare_for<tree_capacities>`).
export using declare = declare_for<tree_capacities>;

/// A command, with its subtree, in a capacity profile: what a family function returns.
/// @tparam Caps The profile.
export template <etcli::capacities Caps = tree_capacities> using subtree = etcli::command_tree<Caps>;

/// A consumer's defaults for the options that sit in its tree: the database's environment variable
/// and file, the default principal, and `--daemon`'s default. A constant, because the tree is, and a structural value, so
/// its texts are fixed-size. The defaults that are not in the tree are `daemon_defaults`.
export struct tree_defaults {
  etcli::fixed_string<64> database_variable_{}; ///< The variable that names the database, or empty for none.
  etcli::fixed_string<64> database_file_{};     ///< The database file when that variable is unset or empty.
  etcli::fixed_string<64> principal_{"local"};  ///< The acting principal when `--principal` is not given.
  daemon_mode daemon_mode_{daemon_mode::join};  ///< `--daemon` when not given: `join` keeps the original client behaviour.
};

/// `centurion-workflow`'s defaults: `$CENTURION_WORKFLOW_DATABASE`, else `centurion-workflow.db`, as `local`.
export inline constexpr tree_defaults centurion_workflow_defaults{
    .database_variable_ = "CENTURION_WORKFLOW_DATABASE", .database_file_ = "centurion-workflow.db", .principal_ = "local"};

/// Accepts any text but the empty one. A text option that is absent reads as empty, so an option that is given and
/// empty would be indistinguishable from one that is not: it is a parse error instead.
/// @param text The value.
/// @return Nothing when the value is accepted, else the reason.
export constexpr auto non_empty(std::string_view text) noexcept -> std::optional<std::string_view> {
  return text.empty() ? std::optional<std::string_view>{"must not be empty"} : std::nullopt;
}

/// The global options (`--database`, `--principal`, `--json`, `--daemon`, `--daemon-wait`), for the consumer's root
/// command. They come first, in that order, so a handler finds them in the root's result; a consumer may add options
/// of its own after them. Every command inherits them, and they are accepted before or after the command words.
/// @tparam Defaults The consumer's defaults.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Own The consumer's own global options, from `declare_for<Caps>::opt`.
/// @param own The consumer's own global options.
/// @return The root's options.
export template <tree_defaults Defaults, etcli::capacities Caps = tree_capacities, typename... Own>
[[nodiscard]] consteval auto global_options(Own... own) -> etcli::option_set<Caps> {
  using profile = declare_for<Caps>;
  return profile::options(
      profile::opt({.long_name_     = "--database",
                    .description_   = "SQLite database file",
                    .value_         = etcli::value_kind::path,
                    .default_value_ = Defaults.database_file_.view(),
                    .environment_   = Defaults.database_variable_.view()}),
      profile::opt({.long_name_     = "--principal",
                    .description_   = "acting principal",
                    .value_         = etcli::value_kind::text,
                    .default_value_ = Defaults.principal_.view()}),
      profile::opt({.long_name_ = "--json", .description_ = "machine-readable output", .value_ = etcli::value_kind::boolean}),
      profile::opt({.long_name_     = "--daemon",
                    .description_   = "how a command reaches the engine daemon",
                    .value_         = etcli::value_kind::choice,
                    .default_value_ = daemon_mode_name(Defaults.daemon_mode_),
                    .completion_    = profile::choice_completion("never", "join", "auto")}),
      profile::opt({.long_name_     = "--daemon-wait",
                    .description_   = "how long to wait for a daemon to answer, such as 10s",
                    .value_         = etcli::value_kind::duration,
                    .default_value_ = "10s"}),
      own...);
}

/// The option type of a profile, as the families' shared options return it.
/// @tparam Caps The profile.
export template <etcli::capacities Caps = tree_capacities> using option = etcli::option_node<Caps>;

/// `--input JSON`: a start's input, `{}` unless given.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto input_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_     = "--input",
                       .description_   = "input JSON",
                       .value_         = etcli::value_kind::text,
                       .default_value_ = "{}",
                       .validator_     = non_empty});
}

/// `--effects JSON` of a start: what the run records of its capability calls, in the protocol's shape
/// (docs/cli.md, "Commands").
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto effects_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--effects",
                       .description_ = "effect log settings as JSON: capture, retention_ms, unclear, park_timeout_ms",
                       .value_       = etcli::value_kind::text,
                       .validator_   = non_empty});
}

/// `--key KEY`: the idempotency key of a start or a control; a new one when not given.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities> [[nodiscard]] consteval auto key_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--key",
                       .description_ = "idempotency key (default: a new one)",
                       .value_       = etcli::value_kind::text,
                       .validator_   = non_empty});
}

/// `--lineage REF`: the lineage reference the caller acts through.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto lineage_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--lineage",
                       .description_ = "lineage reference the caller acts through",
                       .value_       = etcli::value_kind::text,
                       .validator_   = non_empty});
}

/// `--wait`: follow a start until the run settles.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto wait_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--wait",
                       .description_ = "wait until the run settles (through the daemon when one serves the database)",
                       .value_       = etcli::value_kind::boolean});
}

/// `--timeout SECONDS`: how long `--wait` waits, 600 unless given.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto timeout_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_     = "--timeout",
                       .description_   = "seconds to wait with --wait",
                       .value_         = etcli::value_kind::unsigned_integer,
                       .default_value_ = "600"});
}

/// `--local`: start and evaluate in this process.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
export template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto local_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--local",
                       .description_ = "start and evaluate in this process; refused while a daemon serves the database",
                       .value_       = etcli::value_kind::boolean});
}

namespace detail {

/// A string literal as a template argument: the name of an option or positional.
/// @tparam Size The literal's size, terminator included.
template <std::size_t Size> struct name_literal {
  char text_[Size]{}; ///< The characters, terminator included.

  /// Copies a string literal.
  /// @param literal The literal.
  consteval name_literal(char const (&literal)[Size]) {
    std::ranges::copy(literal, text_);
  }

  /// Views the characters without the terminator.
  /// @return The name.
  [[nodiscard]] constexpr auto view() const -> std::string_view {
    return {text_, Size - 1};
  }
};

/// The index `field_index` returns for a name the command doesn't declare.
inline constexpr auto missing = std::numeric_limits<std::size_t>::max();

/// The index of a field in a command's result: its option's index, or the option count plus its positional's.
/// @tparam Tree The consumer's tree.
/// @tparam Command The command.
/// @param name The option's long name with its dashes, or the positional's name.
/// @return The index in the command's result tuple, or `missing`.
template <auto const& Tree, std::size_t Command> consteval auto field_index(std::string_view name) -> std::size_t {
  auto const& node = Tree.nodes_[Command];
  for (std::size_t index = 0; index < node.option_count_; ++index) {
    if (node.options_[index].long_name_.view() == name) {
      return index;
    }
  }
  for (std::size_t index = 0; index < node.positional_count_; ++index) {
    if (node.positionals_[index].name_.view() == name) {
      return node.option_count_ + index;
    }
  }
  return missing;
}

/// Whether the root's first options are the global options, in order.
/// @tparam Tree The consumer's tree.
/// @return Whether they are.
template <auto const& Tree> consteval auto globals_are_declared() -> bool {
  constexpr auto expected = std::array<std::string_view, 5>{"--database", "--principal", "--json", "--daemon", "--daemon-wait"};
  auto const&    root     = Tree.nodes_[0];
  if (root.option_count_ < expected.size()) {
    return false;
  }
  for (std::size_t index = 0; index < expected.size(); ++index) {
    if (root.options_[index].long_name_.view() != expected[index]) {
      return false;
    }
  }
  return true;
}

} // namespace detail

/// Reads one option or positional of the invoked command, by the name it is declared with in the consumer's tree.
/// @tparam Name The option's long name with its dashes, such as `"--input"`, or the positional's name.
/// @tparam Tree The consumer's tree.
/// @tparam Command The invoked command.
/// @param call The invocation.
/// @return The typed value: a `std::string_view` for text and path, `std::uint64_t`, `bool`,
///         `std::chrono::nanoseconds` or `etcli::choice_value` by its kind. An option that was not given has its
///         declared default, or the kind's empty value.
export template <detail::name_literal Name, auto const& Tree, std::size_t Command>
[[nodiscard]] constexpr auto field(etcli::invocation<Tree, Command> const& call) -> auto const& {
  constexpr auto index = detail::field_index<Tree, Command>(Name.view());
  static_assert(index != detail::missing, "centurion commands: the command declares no option or positional of that name");
  return std::get<index>(call.result());
}

/// Whether an option was given on the command line, or filled from its environment variable, as distinct from holding
/// its default or its kind's empty value.
/// @tparam Name The option's long name with its dashes.
/// @tparam Tree The consumer's tree.
/// @tparam Command The invoked command.
/// @param call The invocation.
/// @return Whether it appeared.
export template <detail::name_literal Name, auto const& Tree, std::size_t Command>
[[nodiscard]] constexpr auto given(etcli::invocation<Tree, Command> const& call) -> bool {
  constexpr auto index = detail::field_index<Tree, Command>(Name.view());
  static_assert(index != detail::missing, "centurion commands: the command declares no option of that name");
  static_assert(index < Tree.nodes_[Command].option_count_, "centurion commands: only an option can be given or not");
  return call.state().option_present(Command, index);
}

/// Copies a text value an invocation reads.
/// @param value The value.
/// @return Its text.
export [[nodiscard]] inline auto text_of(std::string_view value) -> std::string {
  return std::string{value};
}

/// Copies an optional text value: an option that has no default reads as empty when it is not given, and a given
/// empty value is a parse error (`non_empty`), so empty means absent.
/// @param value The value.
/// @return The text, or none when it is empty.
export [[nodiscard]] inline auto optional_text(std::string_view value) -> std::optional<std::string> {
  if (value.empty()) {
    return std::nullopt;
  }
  return std::string{value};
}

/// Reads the global options an invocation inherits from the root.
/// @tparam Tree The consumer's tree.
/// @tparam Command The invoked command.
/// @param call The invocation.
/// @return The global options.
export template <auto const& Tree, std::size_t Command>
[[nodiscard]] constexpr auto globals_of(etcli::invocation<Tree, Command> const& call) -> globals {
  static_assert(detail::globals_are_declared<Tree>(),
                "centurion commands: the root's first options must be global_options<defaults>()");
  auto const& root = call.template result<0>();
  return globals{.database_  = std::get<0>(root),
                 .principal_ = std::get<1>(root),
                 .json_      = std::get<2>(root),
                 .daemon_    = static_cast<daemon_mode>(std::get<3>(root).index_),
                 .wait_      = std::chrono::duration_cast<std::chrono::milliseconds>(std::get<4>(root))};
}

/// Runs a command, and turns an exception it lets out into the failure the previous parser reported: `error: <what>` and
/// exit code 1.
/// @tparam Run A callable that returns the command's exit code.
/// @param host The session.
/// @param invocation The context the command runs with.
/// @param run The command.
/// @return Success, or the failure the exit code stands for.
template <typename Run> [[nodiscard]] auto guarded(session& host, context& invocation, Run&& run) -> etcli::handler_result {
  try {
    return host.finish(invocation, std::forward<Run>(run)());
  } catch (std::exception const& failure) {
    invocation.failure_ = std::format("error: {}", failure.what());
    return host.finish(invocation, exit_code::failure);
  }
}

/// A handler for a command with no values of its own: the session opens a context, and the function runs with it.
export struct plain_handler {
  session* host_;              ///< The session the handler runs in.
  exit_code (*run_)(context&); ///< The command.

  /// Runs the command.
  /// @param call The invocation, of any tree that declares the command.
  /// @return Success, or the failure the exit code stands for.
  template <auto const& Tree, std::size_t Command>
  [[nodiscard]] auto operator()(etcli::invocation<Tree, Command> const& call) const -> etcli::handler_result {
    auto invocation = host_->open(globals_of(call));
    return guarded(*host_, invocation, [&] { return run_(invocation); });
  }
};

/// A handler for a command with values: a reader builds the command's arguments from the invocation, and the function
/// runs with the context and them.
/// @tparam Arguments The command's arguments.
/// @tparam Reader A callable from an invocation to `Arguments`.
export template <typename Arguments, typename Reader> struct reading_handler {
  session* host_;                                ///< The session the handler runs in.
  exit_code (*run_)(context&, Arguments const&); ///< The command.
  Reader read_;                                  ///< Reads the arguments.

  /// Runs the command.
  /// @param call The invocation, of any tree that declares the command.
  /// @return Success, or the failure the exit code stands for.
  template <auto const& Tree, std::size_t Command>
  [[nodiscard]] auto operator()(etcli::invocation<Tree, Command> const& call) const -> etcli::handler_result {
    auto invocation = host_->open(globals_of(call));
    return guarded(*host_, invocation, [&] { return run_(invocation, read_(call)); });
  }
};

/// The handler of a command that only groups others (`run`, `bundle`, ...) and of the root: it is a usage error to name
/// it without a subcommand (docs/cli.md, "Exit codes"), not a request for help.
export struct group_handler {
  session*         host_;  ///< The session the handler runs in.
  std::string_view words_; ///< The command's words, such as `run`; empty for the root.

  /// Reports the missing subcommand.
  /// @return The usage failure.
  template <auto const& Tree, std::size_t Command>
  [[nodiscard]] auto operator()(etcli::invocation<Tree, Command> const&) const -> etcli::handler_result {
    return host_->usage(words_.empty() ? std::string{"error: no command given; --help lists them"}
                                       : std::format("error: {} needs a subcommand; {} --help lists them", words_, words_));
  }
};

/// Binds a group command, or the root, to @p host.
/// @param host The session.
/// @param words The command's words, or empty for the root.
/// @return The handler, for `etcli::on`.
export [[nodiscard]] constexpr auto group(session& host, std::string_view words = {}) -> group_handler {
  return group_handler{&host, words};
}

/// Binds a command with no values of its own to @p host.
/// @param host The session.
/// @param run The command.
/// @return The handler, for `etcli::on`.
export [[nodiscard]] constexpr auto handle(session& host, exit_code (*run)(context&)) -> plain_handler {
  return plain_handler{&host, run};
}

/// Binds a command with values to @p host.
/// @tparam Arguments The command's arguments, deduced.
/// @tparam Reader The reader's type, deduced.
/// @param host The session.
/// @param run The command.
/// @param read A callable from an invocation to `Arguments`, usually a generic lambda over `field`.
/// @return The handler, for `etcli::on`.
export template <typename Arguments, typename Reader>
[[nodiscard]] constexpr auto handle(session& host, exit_code (*run)(context&, Arguments const&), Reader read)
    -> reading_handler<Arguments, Reader> {
  return reading_handler<Arguments, Reader>{&host, run, std::move(read)};
}

namespace detail {

/// Makes a family's tuple of entries, or one entry, a tuple of entries.
/// @tparam Part A tuple of entries or one entry.
/// @param part The tuple or the entry.
/// @return The tuple, or a tuple of the one entry.
template <typename Part> constexpr auto as_tuple(Part&& part) {
  if constexpr (requires { std::tuple_size<std::remove_cvref_t<Part>>::value; }) {
    return std::forward<Part>(part);
  } else {
    return std::tuple<std::remove_cvref_t<Part>>{std::forward<Part>(part)};
  }
}

} // namespace detail

/// Builds the handler table of a tree from the entries of several families and a consumer's own entries.
/// @tparam Tree The consumer's tree.
/// @tparam Parts Each a tuple of entries (a family's `*_entries`) or one entry (`etcli::on<...>`).
/// @param parts The entries.
/// @return The table, checked against the tree by etcli: a path that names no command, a command named twice and a
///         handler that doesn't fit its command each stop the build.
export template <auto const& Tree, typename... Parts> [[nodiscard]] constexpr auto handlers_of(Parts&&... parts) {
  return std::apply([](auto... entries) { return etcli::handlers<Tree>(std::move(entries)...); },
                    std::tuple_cat(detail::as_tuple(std::forward<Parts>(parts))...));
}

} // namespace centurion::engine::commands
