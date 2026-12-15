/// @file
/// @brief The `run` command family: start, inspect, control, replay and export workflow runs.
export module centurion.engine.commands.handlers.run;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `run start`.
struct run_start_arguments {
  std::string                bundle_;    ///< `name` or `name@version`.
  std::string                input_;     ///< `--input`.
  std::optional<std::string> key_;       ///< `--key`.
  bool                       wait_{};    ///< `--wait`.
  std::uint64_t              timeout_{}; ///< `--timeout`, in seconds.
  bool                       local_{};   ///< `--local`.
  std::optional<std::string> effects_;   ///< `--effects`.
};

/// The values of `run list`.
struct run_list_arguments {
  bool all_{}; ///< `--all`.
};

/// The values of the commands that take only a run: `run show`, `run history` and `run export`.
struct run_id_arguments {
  std::string run_; ///< The run identifier.
};

/// The values of `run effects`.
struct run_effects_arguments {
  std::string                run_;      ///< The run identifier.
  std::optional<std::string> activity_; ///< `--activity`.
};

/// The values of `run pause`, `run resume` and `run cancel`.
struct run_control_arguments {
  std::string                run_;     ///< The run identifier.
  std::optional<std::string> lineage_; ///< `--lineage`.
  std::optional<std::string> key_;     ///< `--key`.
  std::optional<std::string> reason_;  ///< `--reason`, for `cancel`.
};

/// The values of `run signal`.
struct run_signal_arguments {
  std::string                run_;     ///< The run identifier.
  std::string                name_;    ///< The signal's name.
  std::string                payload_; ///< `--payload`.
  std::optional<std::string> lineage_; ///< `--lineage`.
  std::optional<std::string> key_;     ///< `--key`.
};

/// The values of `run replay`.
struct run_replay_arguments {
  std::string                run_;    ///< The run identifier.
  std::optional<std::string> source_; ///< `--source`.
};

/// Runs `run start`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_start(context& invocation, run_start_arguments const& arguments) -> exit_code;
/// Runs `run list`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_list(context& invocation, run_list_arguments const& arguments) -> exit_code;
/// Runs `run show`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_show(context& invocation, run_id_arguments const& arguments) -> exit_code;
/// Runs `run effects`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_effects(context& invocation, run_effects_arguments const& arguments) -> exit_code;
/// Runs `run prune-effects`.
/// @param invocation The context.
/// @return The command's exit code.
auto run_effects_prune(context& invocation) -> exit_code;
/// Runs `run history`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_history(context& invocation, run_id_arguments const& arguments) -> exit_code;
/// Runs `run pause`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_pause(context& invocation, run_control_arguments const& arguments) -> exit_code;
/// Runs `run resume`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_resume(context& invocation, run_control_arguments const& arguments) -> exit_code;
/// Runs `run cancel`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_cancel(context& invocation, run_control_arguments const& arguments) -> exit_code;
/// Runs `run signal`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_signal(context& invocation, run_signal_arguments const& arguments) -> exit_code;
/// Runs `run replay`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_replay(context& invocation, run_replay_arguments const& arguments) -> exit_code;
/// Runs `run export`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto run_export(context& invocation, run_id_arguments const& arguments) -> exit_code;

namespace detail {

/// The `run` positional every command on one run takes.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @return The positional.
template <etcli::capacities Caps = tree_capacities>
[[nodiscard]] consteval auto run_positional() -> etcli::positional_node<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::pos({.name_ = "run", .description_ = "workflow run identifier"});
}

} // namespace detail

/// The `run` command and its subcommands, for a consumer's root.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group: each an `etcli::command_tree<Caps>`, such as
///         `declare_for<Caps>::cmd(...)` (ADR-0038).
/// @param extra Placed in the group after the engine's own commands, in the order given. A name the group already
///        has makes the tree invalid (`etcli::valid`), which stops the build.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto run_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "run",
       .summary_     = "start, inspect, control and replay workflow runs",
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_        = "start",
                         .summary_     = "start a run of an installed bundle",
                         .options_     = profile::options(input_option<Caps>(), key_option<Caps>(), wait_option<Caps>(),
                                                          timeout_option<Caps>(), local_option<Caps>(), effects_option<Caps>()),
                         .positionals_ = profile::positionals(
                             profile::pos({.name_ = "bundle", .description_ = "name (published version) or name@version"}))}),
           profile::cmd(
               {.name_    = "list",
                .summary_ = "list runs that are not finished (or every run, newest first)",
                .options_ = profile::options(profile::opt(
                    {.long_name_ = "--all", .description_ = "include finished runs", .value_ = etcli::value_kind::boolean}))}),
           profile::cmd(
               {.name_ = "show", .summary_ = "show a run", .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_        = "effects",
                         .summary_     = "list a run's capability calls in order, from its effect log",
                         .options_     = profile::options(profile::opt({.long_name_   = "--activity",
                                                                        .description_ = "only this activity's calls",
                                                                        .value_       = etcli::value_kind::text,
                                                                        .validator_   = non_empty})),
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_ = "prune-effects", .summary_ = "drop the recorded payloads each run's retention allows"}),
           profile::cmd({.name_        = "history",
                         .summary_     = "print a run's event history",
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_        = "pause",
                         .summary_     = "pause a run at its next safe point",
                         .options_     = profile::options(lineage_option<Caps>(), key_option<Caps>()),
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_        = "resume",
                         .summary_     = "resume a paused run",
                         .options_     = profile::options(lineage_option<Caps>(), key_option<Caps>()),
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_        = "cancel",
                         .summary_     = "cancel a run and the activities it owns",
                         .options_     = profile::options(lineage_option<Caps>(), key_option<Caps>(),
                                                          profile::opt({.long_name_   = "--reason",
                                                                        .description_ = "why",
                                                                        .value_       = etcli::value_kind::text,
                                                                        .validator_   = non_empty})),
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd(
               {.name_        = "signal",
                .summary_     = "send a signal to a run's inbox (workflow.receive takes it)",
                .options_     = profile::options(profile::opt({.long_name_     = "--payload",
                                                               .description_   = "payload JSON",
                                                               .value_         = etcli::value_kind::text,
                                                               .default_value_ = "{}",
                                                               .validator_     = non_empty}),
                                                 lineage_option<Caps>(), key_option<Caps>()),
                .positionals_ = profile::positionals(
                    detail::run_positional<Caps>(),
                    profile::pos({.name_ = "name", .description_ = "signal name: letters, digits, '.', ':', '_' and '-'"}))}),
           profile::cmd(
               {.name_    = "replay",
                .summary_ = "re-evaluate a run against its frozen source and report any divergence",
                .options_ = profile::options(profile::opt({.long_name_   = "--source",
                                                           .description_ = "replay this Lua file instead of the frozen source",
                                                           .value_       = etcli::value_kind::path,
                                                           .validator_   = non_empty})),
                .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           profile::cmd({.name_        = "export",
                         .summary_     = "write a run's definition, history, activities and interactions as JSON lines",
                         .positionals_ = profile::positionals(detail::run_positional<Caps>())}),
           extra...)});
}

namespace detail {

/// Reads the arguments of the commands that take only a run.
inline constexpr auto read_run_id = [](auto const& call) { return run_id_arguments{text_of(field<"run">(call))}; };

/// Reads the arguments of `run pause`, `run resume`.
inline constexpr auto read_control = [](auto const& call) {
  return run_control_arguments{.run_     = text_of(field<"run">(call)),
                               .lineage_ = optional_text(field<"--lineage">(call)),
                               .key_     = optional_text(field<"--key">(call)),
                               .reason_  = std::nullopt};
};

} // namespace detail

/// The handlers of the `run` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `run_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto run_entries(session& host) {
  return std::tuple{
      etcli::on<"run">(group(host, "run")),
      etcli::on<"run start">(handle(host, &run_start,
                                    [](auto const& call) {
                                      return run_start_arguments{.bundle_  = text_of(field<"bundle">(call)),
                                                                 .input_   = text_of(field<"--input">(call)),
                                                                 .key_     = optional_text(field<"--key">(call)),
                                                                 .wait_    = field<"--wait">(call),
                                                                 .timeout_ = field<"--timeout">(call),
                                                                 .local_   = field<"--local">(call),
                                                                 .effects_ = optional_text(field<"--effects">(call))};
                                    })),
      etcli::on<"run list">(handle(host, &run_list, [](auto const& call) { return run_list_arguments{field<"--all">(call)}; })),
      etcli::on<"run show">(handle(host, &run_show, detail::read_run_id)),
      etcli::on<"run effects">(handle(host, &run_effects,
                                      [](auto const& call) {
                                        return run_effects_arguments{.run_      = text_of(field<"run">(call)),
                                                                     .activity_ = optional_text(field<"--activity">(call))};
                                      })),
      etcli::on<"run prune-effects">(handle(host, &run_effects_prune)),
      etcli::on<"run history">(handle(host, &run_history, detail::read_run_id)),
      etcli::on<"run pause">(handle(host, &run_pause, detail::read_control)),
      etcli::on<"run resume">(handle(host, &run_resume, detail::read_control)),
      etcli::on<"run cancel">(handle(host, &run_cancel,
                                     [](auto const& call) {
                                       return run_control_arguments{.run_     = text_of(field<"run">(call)),
                                                                    .lineage_ = optional_text(field<"--lineage">(call)),
                                                                    .key_     = optional_text(field<"--key">(call)),
                                                                    .reason_  = optional_text(field<"--reason">(call))};
                                     })),
      etcli::on<"run signal">(handle(host, &run_signal,
                                     [](auto const& call) {
                                       return run_signal_arguments{.run_     = text_of(field<"run">(call)),
                                                                   .name_    = text_of(field<"name">(call)),
                                                                   .payload_ = text_of(field<"--payload">(call)),
                                                                   .lineage_ = optional_text(field<"--lineage">(call)),
                                                                   .key_     = optional_text(field<"--key">(call))};
                                     })),
      etcli::on<"run replay">(handle(host, &run_replay,
                                     [](auto const& call) {
                                       return run_replay_arguments{.run_    = text_of(field<"run">(call)),
                                                                   .source_ = optional_text(field<"--source">(call))};
                                     })),
      etcli::on<"run export">(handle(host, &run_export, detail::read_run_id)),
  };
}

} // namespace centurion::engine::commands::handlers
