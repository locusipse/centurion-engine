/// @file
/// @brief The `script` command family: check or run a Lua script directly.
export module centurion.engine.commands.handlers.script;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `script check`.
struct script_check_arguments {
  std::string                file_;           ///< The Lua script.
  std::string                input_;          ///< `--input`.
  std::optional<std::string> engine_version_; ///< `--engine-version`.
  std::optional<std::string> modules_;        ///< `--modules`: the directory of the script's Lua modules.
};

/// The values of `script run`.
struct script_run_arguments {
  std::string                file_;           ///< The Lua script.
  std::string                input_;          ///< `--input`.
  std::optional<std::string> engine_version_; ///< `--engine-version`.
  std::optional<std::string> modules_;        ///< `--modules`.
  std::optional<std::string> grants_;         ///< `--grants`.
  std::optional<std::string> effects_;        ///< `--effects`.
  bool                       wait_{};         ///< `--wait`.
  std::uint64_t              timeout_{};      ///< `--timeout`, in seconds.
  bool                       local_{};        ///< `--local`.
};

/// Runs `script check`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto script_check(context& invocation, script_check_arguments const& arguments) -> exit_code;
/// Runs `script run`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto script_run(context& invocation, script_run_arguments const& arguments) -> exit_code;

namespace detail {

/// `--engine-version`, shared by `script check` and `script run`.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto engine_version_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--engine-version",
                       .description_ = "Lua host surface, such as lua-5.5-v5 (default: the newest this binary serves)",
                       .value_       = etcli::value_kind::text,
                       .validator_   = non_empty});
}

/// `--modules`, shared by `script check` and `script run`.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The option.
template <etcli::capacities Caps = tree_capacities> [[nodiscard]] consteval auto modules_option() -> etcli::option_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::opt({.long_name_   = "--modules",
                       .description_ = "directory of the script's Lua modules (`require`, lua-5.5-v10 and later)",
                       .value_       = etcli::value_kind::path,
                       .validator_   = non_empty});
}

} // namespace detail

/// The `script` command and its subcommands, for a consumer's root.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group: each an `etcli::command_tree<Caps>`, such as
///         `declare_for<Caps>::cmd(...)` (ADR-0038).
/// @param extra Placed in the group after the engine's own commands, in the order given. A name the group already
///        has makes the tree invalid (`etcli::valid`), which stops the build.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto script_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "script",
       .summary_     = "check or run a Lua script directly",
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_        = "check",
                         .summary_     = "evaluate a script once against an empty history, storing nothing",
                         .options_     = profile::options(input_option<Caps>(), detail::engine_version_option<Caps>(),
                                                          detail::modules_option<Caps>()),
                         .positionals_ = profile::positionals(profile::pos({.name_ = "file", .description_ = "Lua script"}))}),
           profile::cmd({.name_    = "run",
                         .summary_ = "install a script as a generated definition and start a run of it",
                         .options_ = profile::options(
                             input_option<Caps>(), detail::engine_version_option<Caps>(), detail::modules_option<Caps>(),
                             profile::opt({.long_name_   = "--grants",
                                           .description_ = "the run's capability grants, as a JSON array of {capability, limits}",
                                           .value_       = etcli::value_kind::text,
                                           .validator_   = non_empty}),
                             effects_option<Caps>(), wait_option<Caps>(), timeout_option<Caps>(), local_option<Caps>()),
                         .positionals_ = profile::positionals(profile::pos({.name_ = "file", .description_ = "Lua script"}))}),
           extra...)});
}

/// The handlers of the `script` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `script_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto script_entries(session& host) {
  return std::tuple{
      etcli::on<"script">(group(host, "script")),
      etcli::on<"script check">(handle(host, &script_check,
                                       [](auto const& call) {
                                         return script_check_arguments{.file_  = text_of(field<"file">(call)),
                                                                       .input_ = text_of(field<"--input">(call)),
                                                                       .engine_version_ =
                                                                           optional_text(field<"--engine-version">(call)),
                                                                       .modules_ = optional_text(field<"--modules">(call))};
                                       })),
      etcli::on<"script run">(handle(host, &script_run,
                                     [](auto const& call) {
                                       return script_run_arguments{.file_  = text_of(field<"file">(call)),
                                                                   .input_ = text_of(field<"--input">(call)),
                                                                   .engine_version_ =
                                                                       optional_text(field<"--engine-version">(call)),
                                                                   .modules_ = optional_text(field<"--modules">(call)),
                                                                   .grants_  = optional_text(field<"--grants">(call)),
                                                                   .effects_ = optional_text(field<"--effects">(call)),
                                                                   .wait_    = field<"--wait">(call),
                                                                   .timeout_ = field<"--timeout">(call),
                                                                   .local_   = field<"--local">(call)};
                                     })),
  };
}

} // namespace centurion::engine::commands::handlers
