/// @file etcli-run-runner.cppm
/// @brief `etcli.run:runner` — `run`: the policy a program's `main` would
/// otherwise write, returning the exit code.
///
/// The policy is etcli-zig's `cli.run`: help and a handler-less match to stdout
/// with success, a parse error to stderr as one line with the usage code, a
/// handler failure to stderr as `error: <name>` with the failure code, and
/// `--version` and `--about` answered before parsing. What differs is how it
/// reaches the process. It calls no `isatty` or `getenv`, writes to no stream of
/// its own and never exits: the caller passes writers, says whether stdout is a
/// terminal and supplies a lookup for `NO_COLOR`, and `run` returns the code
/// (ADR 0004). That is what makes a whole run checkable in a `static_assert`.
///
/// A write that fails ends the run (SPEC-RUN-11): from the first writer that
/// returns `false` the runner writes nothing more, calls no handler it has not
/// called, and returns `exit_codes::write_error_`.
///
/// With an environment lookup it first fills the options the arguments leave out
/// (SPEC-ENV-1 to -8, ADR 0007) and parses the result; the value then meets the
/// same checks as one typed.

export module etcli.run:runner;

import etcli;
import :writer;
import :handlers;
import :providers;
import :environment;
import :dispatch;
import std;

namespace etcli {

/// @brief Whether `run` colours help.
export enum class color_mode {
  automatic, ///< Colour when stdout is a terminal and `NO_COLOR` is not set.
  always,    ///< Colour regardless.
  never,     ///< Never colour.
};

/// @brief The exit code `run` returns for each outcome.
export struct exit_codes {
  /// @brief Help, version, about, or a handler that succeeded.
  int success_{0};
  /// @brief A parse error, or a value that did not convert.
  int parse_error_{2};
  /// @brief A handler failure the hook did not give a code for.
  int handler_error_{1};
  /// @brief A write or a flush that failed, whatever the run would have returned otherwise.
  int write_error_{1};

  /// @brief Compare two sets of codes.
  /// @return True when each code is equal.
  [[nodiscard]] constexpr auto operator==(exit_codes const&) const -> bool = default;
};

/// @brief What `run` needs from its caller, and the policy it applies.
///
/// The writers are required and bind to lvalues that outlive the run; everything
/// else has a default.
export struct run_options {
  /// @brief Normal output: help, the version and about text, and whatever the handlers write through it.
  writer stdout_;
  /// @brief Diagnostics: parse errors, warnings and handler failures.
  writer stderr_;
  /// @brief The text of the version built-in; empty disables `--version` and `version`.
  std::string_view version_{};
  /// @brief The text of the about built-in; empty falls back to `<root> <version>`.
  std::string_view about_{};
  /// @brief The code for each outcome.
  exit_codes exit_codes_{};
  /// @brief Reports a handler failure itself; empty writes `error: <name>[: <message>]`.
  failure_hook on_handler_failure_{};
  /// @brief Looks an environment variable up; empty means none is seen. Read for `NO_COLOR` and for the environment fallback.
  environment_lookup environment_{};
  /// @brief Whether help is coloured.
  color_mode color_{color_mode::automatic};
  /// @brief Whether stdout is a terminal; read only for `color_mode::automatic`.
  bool stdout_is_terminal_{false};
  /// @brief The program's dynamic completion providers, from `providers<tree>(...)`; empty means `__complete` completes nothing.
  provider_ref providers_{};
};

namespace detail {

/// @brief Whether the root has a command named or aliased `word`.
/// @tparam Tree The declaration tree.
/// @param word The word.
/// @return True when a direct child of the root answers to it.
template <auto Tree>
constexpr auto root_has_command(std::string_view word) -> bool {
  for (std::size_t index = 1; index < Tree.size(); ++index) {
    auto const& node = Tree.nodes_[index];
    if (node.parent_ != 0) {
      continue;
    }
    if (node.name_.view() == word) {
      return true;
    }
    for (std::size_t alias = 0; alias < node.aliases_.size(); ++alias) {
      if (node.aliases_.items_[alias].view() == word) {
        return true;
      }
    }
  }
  return false;
}

/// @brief Whether help is coloured under the options.
/// @param options The run options.
/// @return The decision of SPEC-RUN-7.
constexpr auto colour_help(run_options const& options) -> bool {
  switch (options.color_) {
  case color_mode::always:
    return true;
  case color_mode::never:
    return false;
  case color_mode::automatic:
    break;
  }
  if (!options.stdout_is_terminal_) {
    return false;
  }
  return !(options.environment_ && options.environment_("NO_COLOR").has_value());
}

/// @brief Answer `--version` or `--about` when the arguments are that alone.
/// @tparam Tree The declaration tree.
/// @param arguments The tokens.
/// @param options The run options.
/// @return The exit code when a built-in answered, or nothing.
template <auto Tree>
constexpr auto answer_builtin(borrowed_arguments const& arguments, run_options const& options) -> std::optional<int> {
  if (arguments.size() != 1) {
    return std::nullopt;
  }
  auto const token  = arguments[0];
  bool       failed = false;
  auto const finish = [&] {
    flush_unless_failed(options.stdout_, failed);
    return failed ? options.exit_codes_.write_error_ : options.exit_codes_.success_;
  };
  auto const wants_version = token == "--version" || (token == "version" && !root_has_command<Tree>("version"));
  if (wants_version && !options.version_.empty()) {
    write_line(options.stdout_, failed, options.version_);
    return finish();
  }
  auto const wants_about = token == "--about" || (token == "about" && !root_has_command<Tree>("about"));
  if (wants_about && !options.about_.empty()) {
    write_line(options.stdout_, failed, options.about_);
    return finish();
  }
  if (wants_about && !options.version_.empty()) {
    write_line(options.stdout_, failed, Tree.nodes_[0].name_.view(), " ", options.version_);
    return finish();
  }
  return std::nullopt;
}

} // namespace detail

/// @brief Run a program: parse, warn, call the handler, report, and return the exit code.
///
/// In order (SPEC-RUN-1 to -13): a request the generated scripts make, the
/// arguments `__complete <--option> <prefix>`, is answered first by `complete`
/// through `providers_`, to stdout, with the exit code `success_` or, when a write
/// failed, `write_error_`; it is never parsed, so no handler runs and no
/// environment is read (SPEC-RUN-13). Then a sole `--version` or `--about` (or the word
/// `version` or `about` when the root declares no command of that name) is
/// answered when its text is set. Otherwise, with `environment_` set, the options
/// the arguments leave out are filled from the environment, and the arguments are
/// parsed: a parse error is one line on stderr and `parse_error_`; a help outcome
/// writes the selected command's help to stdout, coloured as `color_` decides,
/// and returns `success_`. On a match, a warning line goes to stderr for the
/// command if it is deprecated and then for each deprecated option used, then the
/// handler is called, or a command without one has its help written. A value that
/// does not convert is `error: invalid value for '<--name>'`, no handler, and
/// `parse_error_`. A handler that succeeds returns `success_`; one that fails goes
/// to `on_handler_failure_` when set, or is written as `error: <name>[: <message>]`,
/// and returns the hook's code or `handler_error_`. Stdout and stderr are
/// flushed at the points the outcome names. The first write or flush that fails
/// ends the run with `write_error_`.
///
/// It never exits the process and allocates nothing. Help is rendered into a
/// buffer sized from the tree at compile time, so a page is never truncated, and
/// a line that quotes argv is written whole.
///
/// @tparam Caps The tree's capacity profile.
/// @tparam Tree The declaration tree the handler table was declared for.
/// @tparam Entries The table's entry types.
/// @param tree The tree, the same value as `Tree`.
/// @param handlers The handler table, from `etcli::handlers<tree>(...)`.
/// @param arguments The tokens to run, program name excluded.
/// @param options The writers, and the policy.
/// @return The exit code the program should use.
export template <capacities Caps, auto Tree, typename... Entries>
[[nodiscard]] constexpr auto run(command_tree<Caps> const& tree, handler_table<Tree, Entries...> const& handlers,
                                 borrowed_arguments const& arguments, run_options const& options) -> int {
  static_assert(std::same_as<command_tree<Caps>, std::remove_cvref_t<decltype(Tree)>>,
                "etcli run: the tree and the handler table were declared with different capacity profiles");
  if (!arguments.empty() && arguments[0] == "__complete") {
    return complete(tree, options.providers_, arguments.subview(1), options.stdout_) ? options.exit_codes_.success_
                                                                                     : options.exit_codes_.write_error_;
  }
  if (auto const answered = detail::answer_builtin<Tree>(arguments, options)) {
    return *answered;
  }

  bool       failed  = false;
  auto const session = detail::session{.out_    = &options.stdout_,
                                       .err_    = &options.stderr_,
                                       .color_  = detail::colour_help(options),
                                       .warn_   = true,
                                       .failed_ = &failed};

  // The environment fallback works on the arguments, before the parse, so the
  // value it adds meets every check a typed one does (ADR 0007).
  environment_storage<Tree, environment_argument_capacity<Tree>> storage{};
  auto                                                           effective = arguments;
  if (options.environment_) {
    auto const filled = with_environment(tree, arguments, options.environment_, storage);
    if (!filled) {
      detail::write_parse_error<Tree>(session, filled.error());
      return failed ? options.exit_codes_.write_error_ : options.exit_codes_.parse_error_;
    }
    effective = *filled;
  }

  auto const result = detail::process(handlers, effective, session);
  if (failed) {
    return options.exit_codes_.write_error_;
  }

  switch (result.outcome_) {
  case dispatch_outcome::help:
  case dispatch_outcome::no_handler:
    detail::flush_unless_failed(options.stdout_, failed);
    return failed ? options.exit_codes_.write_error_ : options.exit_codes_.success_;
  case dispatch_outcome::parse_error:
  case dispatch_outcome::invalid_value:
    return options.exit_codes_.parse_error_;
  case dispatch_outcome::handled:
    break;
  }
  if (!result.failure_) {
    detail::flush_unless_failed(options.stdout_, failed);
    return failed ? options.exit_codes_.write_error_ : options.exit_codes_.success_;
  }
  auto code = std::optional<int>{};
  if (options.on_handler_failure_) {
    code = options.on_handler_failure_(*result.failure_, options.stderr_);
  } else if (result.failure_->message_) {
    detail::write_line(options.stderr_, failed, "error: ", result.failure_->name_, ": ", *result.failure_->message_);
  } else {
    detail::write_line(options.stderr_, failed, "error: ", result.failure_->name_);
  }
  detail::flush_unless_failed(options.stderr_, failed);
  return failed ? options.exit_codes_.write_error_ : code.value_or(options.exit_codes_.handler_error_);
}

} // namespace etcli
