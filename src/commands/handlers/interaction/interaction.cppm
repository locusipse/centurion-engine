/// @file
/// @brief The `interaction` command family: list and answer the questions runs ask (`workflow.interact`).
export module centurion.engine.commands.handlers.interaction;

import std;
import etcli;
import etcli.run;
import centurion.engine.commands.context;
import centurion.engine.commands.tree;

namespace centurion::engine::commands::handlers {

/// The values of `interaction list`.
struct interaction_list_arguments {
  std::size_t status_{}; ///< `--status`: the index of the candidate (`pending`, `answered`, `expired`, `cancelled`).
  std::optional<std::string> lineage_{}; ///< `--lineage`.
};

/// The values of `interaction answer`.
struct interaction_answer_arguments {
  std::string                interaction_; ///< The interaction identifier.
  std::string                answer_;      ///< The answer.
  std::optional<std::string> lineage_;     ///< `--lineage`.
  std::optional<std::string> key_;         ///< `--key`.
};

/// Runs `interaction list`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto interaction_list(context& invocation, interaction_list_arguments const& arguments) -> exit_code;
/// Runs `interaction answer`.
/// @param invocation The context.
/// @param arguments The command's values.
/// @return The command's exit code.
auto interaction_answer(context& invocation, interaction_answer_arguments const& arguments) -> exit_code;

/// The `interaction` command and its subcommands, for a consumer's root.
/// @tparam Caps The capacity profile of the consumer's tree (`tree_capacities` by default).
/// @tparam Extra The consumer's own subcommands of the group: each an `etcli::command_tree<Caps>`, such as
///         `declare_for<Caps>::cmd(...)` (ADR-0038).
/// @param extra Placed in the group after the engine's own commands, in the order given. A name the group already
///        has makes the tree invalid (`etcli::valid`), which stops the build.
/// @return The subtree: with no extra commands, exactly the engine's own.
export template <etcli::capacities Caps = tree_capacities, std::same_as<etcli::command_tree<Caps>>... Extra>
[[nodiscard]] consteval auto interaction_family(Extra... extra) -> etcli::command_tree<Caps> {
  using profile = etcli::declaration_profile<Caps>;
  return profile::cmd(
      {.name_        = "interaction",
       .summary_     = "list and answer the questions runs ask (workflow.interact)",
       .subcommands_ = profile::subcommands(
           profile::cmd({.name_    = "list",
                         .summary_ = "list interactions of runs you own, oldest first",
                         .options_ = profile::options(profile::opt({.long_name_     = "--status",
                                                                    .description_   = "which interactions to list",
                                                                    .value_         = etcli::value_kind::choice,
                                                                    .default_value_ = "pending",
                                                                    .completion_    = profile::choice_completion(
                                                                        "pending", "answered", "expired", "cancelled")}),
                                                      lineage_option<Caps>())}),
           profile::cmd(
               {.name_        = "answer",
                .summary_     = "answer an interaction; its run continues at the next scheduler pass",
                .options_     = profile::options(lineage_option<Caps>(), key_option<Caps>()),
                .positionals_ = profile::positionals(
                    profile::pos({.name_ = "interaction", .description_ = "interaction identifier"}),
                    profile::pos({.name_ = "answer", .description_ = "approve or reject, one of the choices, or any text"}))}),
           extra...)});
}

/// The handlers of the `interaction` commands, bound to @p host, for `handlers_of`. The consumer's tree must declare
/// `interaction_family()` under its root.
/// @param host The session.
/// @return The entries.
export [[nodiscard]] inline auto interaction_entries(session& host) {
  return std::tuple{
      etcli::on<"interaction">(group(host, "interaction")),
      etcli::on<"interaction list">(handle(host, &interaction_list,
                                           [](auto const& call) {
                                             return interaction_list_arguments{.status_ = field<"--status">(call).index_,
                                                                               .lineage_ =
                                                                                   optional_text(field<"--lineage">(call))};
                                           })),
      etcli::on<"interaction answer">(handle(host, &interaction_answer,
                                             [](auto const& call) {
                                               return interaction_answer_arguments{
                                                   .interaction_ = text_of(field<"interaction">(call)),
                                                   .answer_      = text_of(field<"answer">(call)),
                                                   .lineage_     = optional_text(field<"--lineage">(call)),
                                                   .key_         = optional_text(field<"--key">(call))};
                                             })),
  };
}

} // namespace centurion::engine::commands::handlers
