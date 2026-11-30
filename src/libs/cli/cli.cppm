/// @file
/// @brief Command-line parsing for the engine's executables, over CLI11.
///
/// A command tree is plain data: each command has a path of words (`run start`), its positionals
/// and options, and a handler. Global options are declared once, are accepted before the command
/// words, and reach every handler. CLI11 stays inside the implementation unit, so binaries and
/// tests see only these types. Nothing here knows about workflows: a binary's handlers and its
/// exit codes are its own.
export module centurion.engine.cli;

import std;

namespace centurion::engine::cli {

/// Exit status when parsing succeeded and help was printed.
export inline constexpr int exit_help = 0;
/// Exit status for invalid usage: an unknown command, a missing positional, a bad option.
export inline constexpr int exit_usage = 2;

/// One named option.
export struct option_spec {
  std::string                name_;      ///< Long name without dashes, such as `input`.
  std::string                help_;      ///< One-line description.
  bool                       flag_{};    ///< True for a boolean switch that takes no value.
  std::optional<std::string> default_{}; ///< Value when the option is absent.
};

/// One positional argument, in order.
export struct positional_spec {
  std::string name_;           ///< Name used in help and in `arguments::value`.
  std::string help_;           ///< One-line description.
  bool        required_{true}; ///< Whether it must be given.
};

/// The parsed values of one invocation: the command's positionals and options, and the globals.
export class arguments {
  std::map<std::string, std::string, std::less<>> _values;
  std::set<std::string, std::less<>>              _flags;

public:
  /// Records a value; used by the parser and by tests.
  /// @param name The option or positional name.
  /// @param value Its value.
  auto set(std::string name, std::string value) -> void;
  /// Records a switch that was given; used by the parser and by tests.
  /// @param name The switch name.
  auto set_flag(std::string name) -> void;
  /// Returns an option's or positional's value.
  /// @param name The name.
  /// @return The value, or empty when absent with no default.
  [[nodiscard]] auto value(std::string_view name) const -> std::optional<std::string>;
  /// Returns whether a switch was given.
  /// @param name The switch name.
  /// @return Whether it was given.
  [[nodiscard]] auto flag(std::string_view name) const -> bool;
};

/// The streams a handler writes to.
export struct streams {
  std::ostream& out_; ///< Standard output.
  std::ostream& err_; ///< Standard error.
};

/// A command's implementation: returns the process exit status.
export using handler = std::function<int(arguments const&, streams&)>;

/// One command.
export struct command {
  std::vector<std::string>     path_;          ///< The words that select it, such as `{"run", "start"}`.
  std::string                  help_;          ///< One-line description.
  std::vector<positional_spec> positionals_{}; ///< Positionals, in order.
  std::vector<option_spec>     options_{};     ///< Options.
  handler                      handler_{};     ///< The implementation.
};

/// A command-line application: global options, a command tree, and dispatch.
export class application {
  std::string                                     _name;
  std::string                                     _description;
  std::vector<option_spec>                        _globals;
  std::vector<command>                            _commands;
  std::map<std::vector<std::string>, std::string> _groups;

public:
  /// Constructs an application with no commands.
  /// @param name The binary name, for help.
  /// @param description One-line description, for help.
  application(std::string name, std::string description);

  /// Adds a global option, accepted before the command words and passed to every handler.
  /// @param added The option.
  /// @return Success, or a message when the name is empty or already taken.
  auto add_global(option_spec added) -> std::expected<void, std::string>;

  /// Adds a command.
  /// @param added The command.
  /// @return Success, or a message when its path is empty, it has no handler, or the path is taken.
  auto add(command added) -> std::expected<void, std::string>;

  /// Describes a command group, such as `run`, for help. A group without a description is
  /// shown as "<word> commands".
  /// @param path The group's words.
  /// @param help One-line description.
  auto describe(std::vector<std::string> path, std::string help) -> void;

  /// Parses @p argv and runs the selected command.
  /// @param argv The arguments, including the program name.
  /// @param out Standard output.
  /// @param err Standard error.
  /// @return The handler's status; `exit_help` after printing help; `exit_usage` for invalid usage;
  ///         1 when a handler throws.
  auto run(std::span<char const* const> argv, std::ostream& out, std::ostream& err) const -> int;
};

} // namespace centurion::engine::cli
